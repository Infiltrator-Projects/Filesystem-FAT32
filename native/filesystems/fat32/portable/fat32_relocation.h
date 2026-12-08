/* SPDX-License-Identifier: GPL-3.0-or-later
 * Standard FAT32 relocation: ordered native allocation updates, no new
 * proprietary records. A dependency chain drains into a free target;
 * one reusable scratch cluster breaks a cycle. Directory chains stay
 * pinned and file data is verified before changing its live reference.
 * Ordinary FAT is not transactional across arbitrary torn sector writes.
 */
#ifndef IFS_FAT32_NATIVE_RELOCATION_H
#define IFS_FAT32_NATIVE_RELOCATION_H
#define FR_PIN UINT32_MAX
typedef struct {
    uint32_t directory_sector,size;
    uint32_t directory_offset,first,count,target,reserve;
} FatRelocFile;
typedef struct {
    uint32_t cluster,file;
    uint64_t digest;
} FatRelocSlot;
typedef struct {
    IfsFat32Volume geometry;
    uint32_t file_count,slot_count,free_count,policy,copies;
    uint64_t fat_digest;
    int executed;
    FatRelocFile *files;
    FatRelocSlot *slots;
    uint32_t *owner;
    uint32_t file_capacity;
} FatRelocPlan;
static uintptr_t fat_reloc_generation;
static uint64_t fr_hash(const void *data,uint32_t n)
{
    const uint8_t *p=data;
    uint64_t h=UINT64_C(14695981039346656037);
    for(uint32_t i=0u;i<n;++i)h=(h^p[i])*UINT64_C(1099511628211);
    return h;
}
static uint32_t fr_entry(const uint8_t *fat,uint32_t c)
{
    return fat32_meta_u32(fat+(size_t)c*4u)&0x0fffffffu;
}
static void fr_set(uint8_t *fat,uint32_t c,uint32_t n)
{
    uint8_t *p=fat+(size_t)c*4u;
    fat32_meta_p32(p,(fat32_meta_u32(p)&0xf0000000u)|(n&0x0fffffffu));
}
static uint32_t fr_dir_first(const uint8_t *e)
{return ((fat32_meta_u16(e+20u)&0x0fffu)<<16)|fat32_meta_u16(e+26u);}
static void fr_dir_set(uint8_t *e,uint32_t c)
{
    fat32_meta_p16(e+20u,(fat32_meta_u16(e+20u)&0xf000u)|(c>>16));
    fat32_meta_p16(e+26u,c&0xffffu);
}
static int fr_cancel(const IfsFsHostRuntimeV2 *h)
{return h->cancelled && h->cancelled(h->context);}
static int fr_geometry(const IfsFsHostRuntimeV2 *h,IfsFat32Volume *g)
{
    IfsFatV2ProbeIo probe={h,IFS_FS_OK};
    IfsFat32Io io={common_probe_read,&probe,h->volume_bytes};
    if(ifs_fat32_probe(&io,g)!=0)
        return probe.error==IFS_FS_OK?IFS_FS_CORRUPT:probe.error;
    if(!g->cluster_bytes || g->cluster_bytes>65536u ||
       g->cluster_count>0x0fffffedu ||
       !g->fat_copies || g->fat_copies>2u ||
       h->logical_sector_bytes!=g->bytes_per_sector)
        return IFS_FS_UNSUPPORTED;
    const uint64_t bytes=(uint64_t)g->sectors_per_fat*g->bytes_per_sector;
    if(bytes>UINT32_MAX || (uint64_t)(g->cluster_count+2u)*4u>bytes ||
       (uint64_t)(g->cluster_count+2u)*sizeof(FatRelocSlot)>SIZE_MAX ||
       (uint64_t)(g->cluster_count+2u)*sizeof(uint32_t)>SIZE_MAX)
        return IFS_FS_UNSUPPORTED;
    return IFS_FS_OK;
}
static uint64_t fr_offset(const IfsFat32Volume *g,uint32_t cluster)
{return g->data_offset+(uint64_t)(cluster-2u)*g->cluster_bytes;}
static void fr_destroy(const IfsFsHostRuntimeV2 *h,FatRelocPlan *p)
{
    if(!p)return;
    if(p->files)h->release(h->context,p->files);
    if(p->slots)h->release(h->context,p->slots);
    if(p->owner)h->release(h->context,p->owner);
    h->release(h->context,p);
}
static void fat_reloc_discard(void)
{
    fr_destroy(&common_session.host,common_session.reloc_plan);
    common_session.reloc_plan=NULL;common_session.reloc_token=0u;
}
static int fr_plan(void *context,const char *path,uint32_t policy,void **out)
{
    if(!out)return IFS_FS_INVALID;
    *out=NULL;
    if(!common_session_valid(context) || !path)return IFS_FS_INVALID;
    if(path[0]!='/' || path[1] || (policy!=0u && policy!=10u))return IFS_FS_UNSUPPORTED;
    if(common_session.reloc_plan || fat_reloc_generation==UINTPTR_MAX)return IFS_FS_BUSY;
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    IfsFat32Volume g;
    int rc=fr_geometry(h,&g);if(rc!=IFS_FS_OK)return rc;
    uint64_t errors=0u;
    rc=common_v2_check(context,0u,&errors);if(rc!=IFS_FS_OK)return rc;
    if(errors)return IFS_FS_CORRUPT;
    uint8_t boot[4096];
    rc=fat32_meta_read(h,&g,0u,boot);if(rc!=IFS_FS_OK)return rc;
    const uint32_t flags=fat32_meta_u16(boot+40u);
    if((flags&0x80u) && (flags&0x0fu))return IFS_FS_UNSUPPORTED;
    const uint32_t sector=g.bytes_per_sector,unit=g.cluster_bytes;
    const uint32_t fat_bytes=(uint32_t)g.sectors_per_fat*sector;
    const uint32_t limit=g.cluster_count+2u;
    FatRelocPlan *p=h->allocate(h->context,sizeof(*p));
    uint8_t *fat=h->allocate(h->context,fat_bytes);
    uint8_t *data=h->allocate(h->context,unit);
    FatCheckV2 dirs={0};
    if(p)memset(p,0,sizeof(*p));
    if(!p || !fat || !data){rc=IFS_FS_NO_MEMORY;goto done;}
    p->geometry=g;p->policy=policy;p->copies=(flags&0x80u)?1u:g.fat_copies;
    p->owner=h->allocate(h->context,(size_t)limit*sizeof(*p->owner));
    p->slots=h->allocate(h->context,(size_t)limit*sizeof(*p->slots));
    if(!p->owner || !p->slots){rc=IFS_FS_NO_MEMORY;goto done;}
    memset(p->owner,0,(size_t)limit*sizeof(*p->owner));
    rc=ifs_fs_host_read_bytes_v2(h,g.fat_offset,fat,fat_bytes);
    if(rc!=IFS_FS_OK)goto done;
    /* common_v2_check already verified all authoritative 28-bit entries.
     * Per-copy high nibbles and padding are preserved by native updates. */
    p->fat_digest=fr_hash(fat,fat_bytes);
    /* Traverse all directories; reuse the native checker's bounded queue.
     * File records grow with live file count rather than root capacity. */
    rc=check_enqueue(&dirs,g.root_cluster);if(rc!=IFS_FS_OK)goto done;
    uint8_t dir[4096];
    for(uint32_t head=0u;head<dirs.queued;++head){
        uint32_t cluster=dirs.queue[head];
        int finished=0;
        for(;;){
            if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
            if(cluster<2u || cluster>=limit || cluster>=0x0ffffff0u ||
               p->owner[cluster]){rc=IFS_FS_CORRUPT;goto done;}
            p->owner[cluster]=FR_PIN;
            const uint32_t first_sector=(uint32_t)(fr_offset(&g,cluster)/sector);
            for(uint32_t n=0u;n<g.sectors_per_cluster && !finished;++n){
                const uint32_t ds=first_sector+n;
                rc=fat32_meta_read(h,&g,ds,dir);if(rc!=IFS_FS_OK)goto done;
                for(uint32_t at=0u;at<sector;at+=32u){
                    const uint8_t *e=dir+at;
                    if(!e[0]){finished=1;break;}
                    if(e[0]==0xe5u || e[11]==0x0fu || (e[11]&0x08u))continue;
                    if(e[11]&0x10u){
                        if(e[0]=='.' && (e[1]==' ' || e[1]=='.'))continue;
                        rc=check_enqueue(&dirs,fr_dir_first(e));
                        if(rc!=IFS_FS_OK)goto done;
                        continue;
                    }
                    const uint32_t size=fat32_meta_u32(e+28),blocks=size/unit+(size%unit!=0u);
                    if(!blocks){if(fr_dir_first(e)){rc=IFS_FS_CORRUPT;goto done;}continue;}
                    if(blocks>limit-2u || blocks>limit-p->slot_count){rc=IFS_FS_CORRUPT;goto done;}
                    if(p->file_count==p->file_capacity){
                        uint32_t cap=p->file_capacity;
                        cap=!cap?16u:cap>limit/2u?limit:cap*2u;
                        if(cap<=p->file_capacity || (uint64_t)cap*sizeof(*p->files)>SIZE_MAX){
                            rc=IFS_FS_NO_MEMORY;goto done;
                        }
                        FatRelocFile *grown=h->allocate(h->context,(size_t)cap*sizeof(*grown));
                        if(!grown){rc=IFS_FS_NO_MEMORY;goto done;}
                        if(p->files){memcpy(grown,p->files,(size_t)p->file_count*sizeof(*grown));h->release(h->context,p->files);}
                        p->files=grown;p->file_capacity=cap;
                    }
                    FatRelocFile *f=&p->files[p->file_count];
                    *f=(FatRelocFile){.directory_sector=ds,.directory_offset=at,
                        .size=size,.first=p->slot_count,.count=blocks};
                    uint32_t fc=fr_dir_first(e);
                    for(uint32_t k=0u;k<blocks;++k){
                        if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
                        if(fc<2u || fc>=limit || fc>=0x0ffffff0u || p->owner[fc]){
                            rc=IFS_FS_CORRUPT;goto done;
                        }
                        const uint32_t next=fr_entry(fat,fc);
                        if((k+1u==blocks && next<0x0ffffff8u) ||
                           (k+1u<blocks && (next<2u || next>=limit || next>=0x0ffffff0u))){
                            rc=IFS_FS_CORRUPT;goto done;
                        }
                        rc=ifs_fs_host_read_bytes_v2(h,fr_offset(&g,fc),data,unit);
                        if(rc!=IFS_FS_OK)goto done;
                        p->slots[p->slot_count]=(FatRelocSlot){fc,p->file_count,fr_hash(data,unit)};
                        p->owner[fc]=++p->slot_count;fc=next;
                    }
                    ++p->file_count;
                }
            }
            const uint32_t next=fr_entry(fat,cluster);
            if(next>=0x0ffffff8u)break;
            cluster=next;
        }
    }
    for(uint32_t c=2u;c<limit;++c){
        const uint32_t value=fr_entry(fat,c);
        if(!value){
            if(p->owner[c]){rc=IFS_FS_CORRUPT;goto done;}
            if(c>=0x0ffffff0u)p->owner[c]=FR_PIN;
            else ++p->free_count;
        }else if(!p->owner[c]){
            if(value<0x0ffffff0u || value>0x0ffffff7u){rc=IFS_FS_CORRUPT;goto done;}
            p->owner[c]=FR_PIN;
        }
    }
    /* Unlike an allocate-new-file strategy, the goal may occupy existing
     * movable file clusters. Execution resolves these overlaps through a
     * single free scratch cluster. Reserved and bad clusters remain pinned. */
    uint32_t cursor=2u;
    for(uint32_t i=0u;i<p->file_count;++i){
        FatRelocFile *f=&p->files[i];
        if(!f->count)continue;
        f->reserve=policy?(uint32_t)((f->count+9u)/10u):0u;
        const uint32_t need=(uint32_t)f->count+f->reserve;
        uint32_t run=0u;
        for(;cursor<limit;++cursor){
            run=p->owner[cursor]==FR_PIN?0u:run+1u;
            if(run==need)break;
        }
        if(cursor==limit){rc=IFS_FS_NO_SPACE;goto done;}
        f->target=(uint32_t)(cursor+1u-need);++cursor;
    }
    if(!p->free_count){
        for(uint32_t i=0u;i<p->file_count;++i){
            const FatRelocFile *f=&p->files[i];
            for(uint32_t j=0u;j<f->count;++j)
                if(p->slots[f->first+j].cluster!=f->target+j){
                    rc=IFS_FS_NO_SPACE;goto done;
                }
        }
    }
    common_session.reloc_plan=p;common_session.reloc_token=++fat_reloc_generation;
    *out=(void *)common_session.reloc_token;p=NULL;rc=IFS_FS_OK;
done:
    if(dirs.queue)h->release(h->context,dirs.queue);
    if(data)h->release(h->context,data);
    if(fat)h->release(h->context,fat);
    fr_destroy(h,p);
    return rc;
}
static FatRelocPlan *fr_token(void *context,void *token)
{
    if(!common_session_valid(context) || !token ||
       (uintptr_t)token!=common_session.reloc_token)return NULL;
    return common_session.reloc_plan;
}
/* Update one native 28-bit allocation entry on the authoritative copies.
 * The FAT32 entry never straddles a sector. Preserve the reserved nibble.
 * Secondary-first ordering keeps the primary reference last. */
static int fr_link(FatRelocPlan *p,uint8_t *fat,uint32_t cluster,uint32_t next)
{
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    const IfsFat32Volume *g=&p->geometry;
    const uint32_t sector=g->bytes_per_sector,n=cluster*4u/sector,off=cluster*4u%sector;
    const uint32_t base=(uint32_t)(g->fat_offset/sector);
    const uint32_t old=fr_entry(fat,cluster);
    uint8_t block[4096],verify[4096];
    for(uint32_t copy=p->copies;copy>0u;--copy){
        const uint32_t target=base+(copy-1u)*g->sectors_per_fat+n;
        int rc=fat32_meta_read(h,g,target,block);if(rc!=IFS_FS_OK)return rc;
        if((fat32_meta_u32(block+off)&0x0fffffffu)!=old)return IFS_FS_CORRUPT;
        fat32_meta_p32(block+off,(fat32_meta_u32(block+off)&0xf0000000u)|next);
        rc=fat32_meta_write(h,g,target,block);if(rc!=IFS_FS_OK)return rc;
        rc=fat32_meta_read(h,g,target,verify);if(rc!=IFS_FS_OK)return rc;
        if(memcmp(block,verify,sector))return IFS_FS_IO_ERROR;
    }
    int rc=fat32_meta_flush(h);if(rc==IFS_FS_OK)fr_set(fat,cluster,next);
    return rc;
}
/* Standard FAT32 FSInfo is advisory. Invalidate the cached free count and
 * next allocation hint before any move, including a valid backup FSInfo.
 * This remains correct if power is lost with an allocated orphan. */
static int fr_invalidate_fsinfo(const IfsFsHostRuntimeV2 *h,const IfsFat32Volume *g)
{
    uint8_t boot[4096],block[4096];
    int rc=fat32_meta_read(h,g,0u,boot);if(rc!=IFS_FS_OK)return rc;
    const uint32_t reserved=fat32_meta_u16(boot+14u),info=fat32_meta_u16(boot+48u),backup=fat32_meta_u16(boot+50u);
    if(!info || info>=reserved || info==backup)return IFS_FS_OK;
    uint32_t sectors[2]={info,backup && backup<reserved && backup+info<reserved?backup+info:info};
    for(unsigned i=0u;i<2u;++i){
        if(i && sectors[i]==sectors[0])continue;
        rc=fat32_meta_read(h,g,sectors[i],block);if(rc!=IFS_FS_OK)return rc;
        if(fat32_meta_u32(block)!=0x41615252u || fat32_meta_u32(block+484u)!=0x61417272u ||
           fat32_meta_u32(block+508u)!=0xaa550000u)continue;
        fat32_meta_p32(block+488u,UINT32_MAX);fat32_meta_p32(block+492u,UINT32_MAX);
        rc=fat32_meta_write(h,g,sectors[i],block);if(rc!=IFS_FS_OK)return rc;
    }
    return fat32_meta_flush(h);
}
static int fr_move(FatRelocPlan *p,uint32_t slot,uint32_t dest,
                   uint8_t *fat,uint8_t *data,uint8_t *copy,
                   uint64_t *moved)
{
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    const IfsFat32Volume *g=&p->geometry;
    const uint32_t sector=g->bytes_per_sector,unit=g->cluster_bytes;
    if(slot>=p->slot_count || dest<2u || dest>=g->cluster_count+2u ||
       dest>=0x0ffffff0u || p->owner[dest] || fr_entry(fat,dest))
        return IFS_FS_CORRUPT;
    FatRelocSlot *s=&p->slots[slot];
    FatRelocFile *f=&p->files[s->file];
    const uint32_t src=s->cluster,logical=slot-f->first;
    if(src<2u || src>=g->cluster_count+2u || logical>=f->count ||
       p->owner[src]!=slot+1u)return IFS_FS_CORRUPT;
    const uint32_t next=fr_entry(fat,src);
    if((logical+1u<f->count && next!=p->slots[slot+1u].cluster) ||
       (logical+1u==f->count && next<0x0ffffff8u))return IFS_FS_CORRUPT;
    if(fr_cancel(h))return IFS_FS_BUSY;
    uint8_t dir[4096];
    if(!logical){
        int rc=fat32_meta_read(h,g,f->directory_sector,dir);if(rc!=IFS_FS_OK)return rc;
        uint8_t *e=dir+f->directory_offset;
        if(!e[0] || e[0]==0xe5u || (e[11]&0x18u) ||
           fr_dir_first(e)!=src || fat32_meta_u32(e+28)!=f->size)
            return IFS_FS_CORRUPT;
        fr_dir_set(e,dest);
    }else if(fr_entry(fat,p->slots[slot-1u].cluster)!=src)
        return IFS_FS_CORRUPT;
    int rc=ifs_fs_host_read_bytes_v2(h,fr_offset(g,src),data,unit);
    if(rc!=IFS_FS_OK)return rc;
    if(fr_hash(data,unit)!=s->digest)return IFS_FS_CORRUPT;
    rc=ifs_fs_host_write_bytes_v2(h,fr_offset(g,dest),data,unit);
    if(rc!=IFS_FS_OK)return rc;
    rc=fat32_meta_flush(h);if(rc!=IFS_FS_OK)return rc;
    rc=ifs_fs_host_read_bytes_v2(h,fr_offset(g,dest),copy,unit);
    if(rc!=IFS_FS_OK)return rc;
    if(memcmp(data,copy,unit))return IFS_FS_IO_ERROR;
    /* Copy is durable; publish the new link, switch the live reference,
     * and only then free the old allocation. An interruption may leave
     * orphaned allocation or inconsistent mirrors, not a private journal. */
    rc=fr_link(p,fat,dest,next);if(rc!=IFS_FS_OK)return rc;
    if(logical){
        rc=fr_link(p,fat,p->slots[slot-1u].cluster,dest);if(rc!=IFS_FS_OK)return rc;
    }else{
        rc=fat32_meta_write(h,g,f->directory_sector,dir);if(rc!=IFS_FS_OK)return rc;
        rc=fat32_meta_flush(h);if(rc!=IFS_FS_OK)return rc;
        uint8_t verified[4096];
        rc=fat32_meta_read(h,g,f->directory_sector,verified);if(rc!=IFS_FS_OK)return rc;
        if(memcmp(dir,verified,sector))return IFS_FS_IO_ERROR;
    }
    rc=fr_link(p,fat,src,0u);if(rc!=IFS_FS_OK)return rc;
    p->owner[src]=0u;p->owner[dest]=(uint32_t)(slot+1u);
    s->cluster=(uint32_t)dest;
    const uint64_t remaining=f->size-(uint64_t)logical*unit;
    *moved+=remaining<unit?remaining:unit;
    return IFS_FS_OK;
}
static int fr_drain(FatRelocPlan *p,const uint32_t *goal,uint32_t free_cluster,
                    uint8_t *fat,uint8_t *data,uint8_t *copy,uint64_t *moved)
{
    while(goal[free_cluster]){
        uint32_t slot=goal[free_cluster]-1u,src=p->slots[slot].cluster;
        int rc=fr_move(p,slot,free_cluster,fat,data,copy,moved);
        if(rc!=IFS_FS_OK)return rc;
        free_cluster=src;
    }
    return IFS_FS_OK;
}
static int fr_execute(void *context,void *token,uint64_t *moved)
{
    if(!moved)return IFS_FS_INVALID;
    *moved=0u;
    FatRelocPlan *p=fr_token(context,token);
    if(!p)return IFS_FS_INVALID;
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    const IfsFat32Volume *g=&p->geometry;
    if(!ifs_fs_host_v2_valid(h) || (h->capabilities&IFS_FS_HOST_READ_ONLY) ||
       !(h->capabilities&IFS_FS_HOST_EXCLUSIVE) || !(h->capabilities&IFS_FS_HOST_DURABLE) ||
       !h->write_at || !h->flush)return IFS_FS_ACCESS;
    if(p->executed)return IFS_FS_BUSY;
    const uint32_t unit=g->cluster_bytes;
    const uint32_t fat_bytes=(uint32_t)g->sectors_per_fat*g->bytes_per_sector;
    uint8_t *fat=h->allocate(h->context,fat_bytes);
    uint8_t *data=h->allocate(h->context,unit),*copy=h->allocate(h->context,unit);
    uint32_t *goal=h->allocate(h->context,(size_t)(g->cluster_count+2u)*sizeof(*goal));
    int rc=IFS_FS_NO_MEMORY;
    if(!fat || !data || !copy || !goal)goto done;
    memset(goal,0,(size_t)(g->cluster_count+2u)*sizeof(*goal));
    for(uint32_t i=0u;i<p->file_count;++i){
        const FatRelocFile *f=&p->files[i];
        for(uint32_t k=0u;k<f->count;++k)goal[f->target+k]=f->first+k+1u;
    }
    rc=ifs_fs_host_read_bytes_v2(h,g->fat_offset,fat,fat_bytes);
    if(rc!=IFS_FS_OK)goto done;
    if(fr_hash(fat,fat_bytes)!=p->fat_digest){rc=IFS_FS_CORRUPT;goto done;}
    /* FatFs caches cannot coexist with direct provider-owned metadata
     * transactions. Close the native mount, retain its callback transport,
     * and remount it only after all checkpoints have completed. */
    IfsFatfsIo io=device;
    if(detach()!=0){rc=IFS_FS_IO_ERROR;goto done;}
    p->executed=-1;
    rc=fr_invalidate_fsinfo(h,g);if(rc!=IFS_FS_OK)goto fault;
    /* Reverse target map: drain paths into free destinations first.
     * After these paths, every remaining dependency is a cycle. */
    for(uint32_t i=0u;i<p->file_count;++i){
        const FatRelocFile *f=&p->files[i];
        for(uint32_t j=0u;j<f->count;++j){
            const uint32_t slot=f->first+j,target=f->target+j;
            if(p->slots[slot].cluster==target || p->owner[target])continue;
            rc=fr_drain(p,goal,target,fat,data,copy,moved);
            if(rc!=IFS_FS_OK)goto fault;
        }
    }
    uint32_t spare=2u;
    for(uint32_t slot=0u;slot<p->slot_count;++slot){
        const FatRelocFile *f=&p->files[p->slots[slot].file];
        const uint32_t target=f->target+slot-f->first;
        if(p->slots[slot].cluster==target)continue;
        while(spare<g->cluster_count+2u && (p->owner[spare] || goal[spare]))++spare;
        if(spare==g->cluster_count+2u){rc=IFS_FS_NO_SPACE;goto fault;}
        const uint32_t src=p->slots[slot].cluster;
        rc=fr_move(p,slot,spare,fat,data,copy,moved);if(rc!=IFS_FS_OK)goto fault;
        rc=fr_drain(p,goal,src,fat,data,copy,moved);if(rc!=IFS_FS_OK)goto fault;
    }
    if(attach(&io)!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    p->executed=1;rc=IFS_FS_OK;goto done;
fault:
    /* Stop after a failed native update; the standard checker must
     * distinguish allocated orphans and mirror disagreement. */
    common_session.mutation_fault=1;
done:
    if(copy)h->release(h->context,copy);
    if(data)h->release(h->context,data);
    if(goal)h->release(h->context,goal);
    if(fat)h->release(h->context,fat);
    return rc;
}
static int fr_verify(void *context,void *token)
{
    FatRelocPlan *p=fr_token(context,token);
    if(!p || p->executed!=1)return IFS_FS_INVALID;
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    const IfsFat32Volume *g=&p->geometry;
    uint64_t errors=0u;
    int rc=common_v2_check(context,0u,&errors);if(rc!=IFS_FS_OK)return rc;
    if(errors)return IFS_FS_CORRUPT;
    uint8_t *fat=h->allocate(h->context,(size_t)g->sectors_per_fat*g->bytes_per_sector);
    uint8_t *data=h->allocate(h->context,g->cluster_bytes);
    if(!fat || !data){rc=IFS_FS_NO_MEMORY;goto done;}
    rc=ifs_fs_host_read_bytes_v2(h,g->fat_offset,fat,(uint32_t)g->sectors_per_fat*g->bytes_per_sector);
    if(rc!=IFS_FS_OK)goto done;
    uint32_t free_count=0u;
    for(uint32_t c=2u;c<g->cluster_count+2u && c<0x0ffffff0u;++c)
        if(!fr_entry(fat,c))++free_count;
    if(free_count!=p->free_count){rc=IFS_FS_CORRUPT;goto done;}
    uint8_t dir[4096];
    for(uint32_t i=0u;i<p->file_count;++i){
        const FatRelocFile *f=&p->files[i];
        rc=fat32_meta_read(h,g,f->directory_sector,dir);if(rc!=IFS_FS_OK)goto done;
        const uint8_t *e=dir+f->directory_offset;
        if(!e[0] || e[0]==0xe5u || (e[11]&0x18u) ||
           fr_dir_first(e)!=(f->count?f->target:0u) || fat32_meta_u32(e+28)!=f->size){
            rc=IFS_FS_CORRUPT;goto done;
        }
        for(uint32_t j=0u;j<f->count;++j){
            if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
            const uint32_t cluster=f->target+j,next=fr_entry(fat,cluster);
            if(p->slots[f->first+j].cluster!=cluster ||
               (j+1u<f->count && next!=cluster+1u) ||
               (j+1u==f->count && next<0x0ffffff8u)){
                rc=IFS_FS_CORRUPT;goto done;
            }
            rc=ifs_fs_host_read_bytes_v2(h,fr_offset(g,cluster),data,g->cluster_bytes);
            if(rc!=IFS_FS_OK)goto done;
            if(fr_hash(data,g->cluster_bytes)!=p->slots[f->first+j].digest){
                rc=IFS_FS_CORRUPT;goto done;
            }
        }
        for(uint32_t j=0u;j<f->reserve;++j)
            if(fr_entry(fat,f->target+f->count+j)){rc=IFS_FS_CORRUPT;goto done;}
    }
    rc=IFS_FS_OK;
done:
    if(data)h->release(h->context,data);
    if(fat)h->release(h->context,fat);
    return rc;
}
static int fr_recover(void *context,uint32_t flags,uint64_t *repaired)
{
    if(!repaired)return IFS_FS_INVALID;
    *repaired=0u;
    if(!common_session_valid(context) || flags)return IFS_FS_INVALID;
    if(common_session.host.capabilities&IFS_FS_HOST_READ_ONLY)return IFS_FS_ACCESS;
    if(common_session.reloc_plan)return IFS_FS_BUSY;
    int rc;
    uint64_t errors=0u;rc=common_v2_check(context,0u,&errors);
    if(rc!=IFS_FS_OK || errors)return rc!=IFS_FS_OK?rc:IFS_FS_CORRUPT;
    return IFS_FS_OK;
}
static int guarded_fr_plan(void *v,const char *path,uint32_t policy,void **p)
{
    if(p)*p=NULL;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(fr_plan(v,path,policy,p));
}
static int guarded_fr_execute(void *v,void *p,uint64_t *moved)
{
    if(moved)*moved=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(fr_execute(v,p,moved));
}
static int guarded_fr_verify(void *v,void *p)
{
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(fr_verify(v,p));
}
static int guarded_fr_recover(void *v,uint32_t flags,uint64_t *repaired)
{
    if(repaired)*repaired=0u;
    if(!v2_enter_operation())return IFS_FS_BUSY;
    return v2_leave_operation(fr_recover(v,flags,repaired));
}
static void guarded_fr_release(void *v,void *p)
{
    if(!v2_enter_operation())return;
    if(common_session.mounted && v && (uintptr_t)v==common_session.active_handle &&
       p && (uintptr_t)p==common_session.reloc_token)fat_reloc_discard();
    (void)v2_leave_operation(IFS_FS_OK);
}
#endif
