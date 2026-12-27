/* SPDX-License-Identifier: GPL-3.0-or-later
 * Standard FAT32 relocation: ordered native allocation updates, no new
 * proprietary records. Adaptive range splices fill free targets;
 * reusable scratch ranges break allocation cycles. Directory chains stay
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
    uint32_t file_count,slot_count,free_count,policy,copies,io_clusters;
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
static int fr_schedule(FatRelocPlan *,const IfsFsHostRuntimeV2 *,
                       uint8_t *,uint8_t *,uint8_t *,uint64_t *);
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
     * reusable free scratch ranges. Reserved and bad clusters remain pinned. */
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
    /* Simulate the exact range scheduler without changing the live snapshot. */
    FatRelocPlan trial=*p;
    trial.slots=h->allocate(h->context,(size_t)limit*sizeof(*trial.slots));
    trial.owner=h->allocate(h->context,(size_t)limit*sizeof(*trial.owner));
    if(!trial.slots || !trial.owner)rc=IFS_FS_NO_MEMORY;
    else{
        memcpy(trial.slots,p->slots,(size_t)p->slot_count*sizeof(*trial.slots));
        memcpy(trial.owner,p->owner,(size_t)limit*sizeof(*trial.owner));
        uint64_t ignored=0u;
        rc=fr_schedule(&trial,h,NULL,NULL,NULL,&ignored);
    }
    if(trial.slots)h->release(h->context,trial.slots);
    if(trial.owner)h->release(h->context,trial.owner);
    if(rc!=IFS_FS_OK)goto done;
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
/* Publish only bits changed by this stage, preserving unrelated packed
 * entries and mirror padding. Whole-sector I/O is required; all mirrors
 * reach durable storage before changing the live directory pointer. */
static int fr_foreign_fat(const IfsFsHostRuntimeV2 *h,const FatRelocPlan *p,
                          uint8_t *fat,const uint8_t *after)
{
    const IfsFat32Volume *g=&p->geometry;
    uint32_t sector=g->bytes_per_sector,width=((uint32_t)g->sectors_per_fat*g->bytes_per_sector)/g->bytes_per_sector;
    uint32_t base=(uint32_t)(g->fat_offset/sector);
    uint8_t block[4096],verify[4096];
    for(uint32_t copy=p->copies;copy>0u;--copy){
        for(uint32_t n=0u;n<width;++n){
            const uint8_t *old=fat+(size_t)n*sector,*now=after+(size_t)n*sector;
            if(!memcmp(old,now,sector))continue;
            uint32_t target=base+(copy-1u)*g->sectors_per_fat+n;
            int rc=fat32_meta_read(h,g,target,block);if(rc!=IFS_FS_OK)return rc;
            for(uint32_t k=0u;k<sector;++k){
                uint8_t mask=(uint8_t)(old[k]^now[k]);
                if((block[k]&mask)!=(old[k]&mask))return IFS_FS_CORRUPT;
                block[k]=(uint8_t)((block[k]&~mask)|(now[k]&mask));
            }
            rc=fat32_meta_write(h,g,target,block);if(rc!=IFS_FS_OK)return rc;
            rc=fat32_meta_read(h,g,target,verify);if(rc!=IFS_FS_OK)return rc;
            if(memcmp(block,verify,sector))return IFS_FS_IO_ERROR;
        }
    }
    int rc=fat32_meta_flush(h);
    if(rc==IFS_FS_OK)memcpy(fat,after,(size_t)width*sector);
    return rc;
}
/* A range is the transaction unit, including the one-cluster case.
 * Destinations are free and distinct. The old chain remains reachable
 * until the new data and chain have been committed to every FAT mirror. */

static int fr_move_range(FatRelocPlan *p,const IfsFsHostRuntimeV2 *h,
                         uint32_t slot,uint32_t count,const uint32_t *dest,
                         uint8_t *fat,uint8_t *after,uint8_t *data,
                         uint8_t *copy,uint64_t *moved)
{
    const IfsFat32Volume *g=&p->geometry;
    const uint32_t unit=g->cluster_bytes,sector=g->bytes_per_sector;
    const uint32_t fat_bytes=((uint32_t)g->sectors_per_fat*g->bytes_per_sector);
    if(!count || slot>=p->slot_count || count>p->slot_count-slot)return IFS_FS_CORRUPT;
    const FatRelocFile *f=&p->files[p->slots[slot].file];
    const uint32_t logical=slot-f->first;
    if(logical>=f->count || count>f->count-logical)return IFS_FS_CORRUPT;
    const uint32_t prev=logical?p->slots[slot-1u].cluster:0u;
    if(fr_cancel(h))return IFS_FS_BUSY;
    const uint32_t end=slot+count;
    for(uint32_t j=0u;j<count;++j){
        const uint32_t src=p->slots[slot+j].cluster,d=dest[j];
        if(src<2u || src>=g->cluster_count+2u || d<2u ||
           d>=g->cluster_count+2u || d>=0x0ffffff0u || p->owner[src]!=slot+j+1u || p->owner[d])
            return IFS_FS_CORRUPT;
        if(fat && (fr_entry(fat,d) ||
           (slot+j+1u<f->first+f->count?
              fr_entry(fat,src)!=p->slots[slot+j+1u].cluster:
              fr_entry(fat,src)<0x0ffffff8u)))return IFS_FS_CORRUPT;
    }
    if(fat){
        uint8_t dir[4096],verified[4096];
        uint8_t *entry=NULL;
        int rc;
        if(prev){
            if(fr_entry(fat,prev)!=p->slots[slot].cluster)return IFS_FS_CORRUPT;
        }else{
            rc=fat32_meta_read(h,g,f->directory_sector,dir);
            if(rc!=IFS_FS_OK)return rc;
            entry=dir+f->directory_offset;
            if(!entry[0] || entry[0]==0xe5u || (entry[11]&0x18u) ||
               fr_dir_first(entry)!=p->slots[slot].cluster ||
               fat32_meta_u32(entry+28)!=f->size)return IFS_FS_CORRUPT;
        }
        const uint32_t limit=p->io_clusters;
        for(uint32_t j=0u;j<count;){
            if(fr_cancel(h))return IFS_FS_BUSY;
            uint32_t n=1u;
            while(n<limit && j+n<count && dest[j+n]==dest[j]+n)++n;
            for(uint32_t k=0u;k<n;){
                const uint32_t src=p->slots[slot+j+k].cluster;
                uint32_t run=1u;
                while(k+run<n && p->slots[slot+j+k+run].cluster==src+run)++run;
                rc=ifs_fs_host_read_bytes_v2(h,fr_offset(g,src),data+(size_t)k*unit,run*unit);
                if(rc!=IFS_FS_OK)return rc;
                for(uint32_t x=0u;x<run;++x)
                    if(fr_hash(data+(size_t)(k+x)*unit,unit)!=p->slots[slot+j+k+x].digest)
                        return IFS_FS_CORRUPT;
                k+=run;
            }
            rc=ifs_fs_host_write_bytes_v2(h,fr_offset(g,dest[j]),data,n*unit);
            if(rc!=IFS_FS_OK)return rc;
            j+=n;
        }
        rc=fat32_meta_flush(h);if(rc!=IFS_FS_OK)return rc;
        for(uint32_t j=0u;j<count;){
            if(fr_cancel(h))return IFS_FS_BUSY;
            uint32_t n=1u;
            while(n<limit && j+n<count && dest[j+n]==dest[j]+n)++n;
            rc=ifs_fs_host_read_bytes_v2(h,fr_offset(g,dest[j]),copy,n*unit);
            if(rc!=IFS_FS_OK)return rc;
            for(uint32_t k=0u;k<n;++k)
                if(fr_hash(copy+(size_t)k*unit,unit)!=p->slots[slot+j+k].digest)
                    return IFS_FS_IO_ERROR;
            j+=n;
        }
        /* Prepare the complete replacement chain through its successor. */
        memcpy(after,fat,fat_bytes);
        const uint32_t next=fr_entry(fat,p->slots[end-1u].cluster);
        for(uint32_t j=0u;j<count;++j)
            fr_set(after,dest[j],j+1u<count?dest[j+1u]:next);
        rc=fr_foreign_fat(h,p,fat,after);if(rc!=IFS_FS_OK)return rc;
        /* One live splice, in a single sector, publishes the range. */
        if(prev){
            memcpy(after,fat,fat_bytes);
            fr_set(after,prev,dest[0]);
            rc=fr_foreign_fat(h,p,fat,after);if(rc!=IFS_FS_OK)return rc;
        }else{
            fr_dir_set(entry,dest[0]);
            rc=fat32_meta_write(h,g,f->directory_sector,dir);if(rc!=IFS_FS_OK)return rc;
            rc=fat32_meta_flush(h);if(rc!=IFS_FS_OK)return rc;
            rc=fat32_meta_read(h,g,f->directory_sector,verified);if(rc!=IFS_FS_OK)return rc;
            if(memcmp(dir,verified,sector))return IFS_FS_IO_ERROR;
        }
        /* Reclaim the disconnected old range in one metadata stage. */
        memcpy(after,fat,fat_bytes);
        for(uint32_t j=0u;j<count;++j)fr_set(after,p->slots[slot+j].cluster,0u);
        rc=fr_foreign_fat(h,p,fat,after);if(rc!=IFS_FS_OK)return rc;
        const uint64_t remaining=f->size-(uint64_t)logical*unit;
        const uint64_t bytes=(uint64_t)count*unit;
        *moved+=remaining<bytes?remaining:bytes;
    }
    for(uint32_t j=0u;j<count;++j){
        p->owner[p->slots[slot+j].cluster]=0u;
        p->owner[dest[j]]=(uint32_t)(slot+j+1u);
        p->slots[slot+j].cluster=dest[j];
    }
    return IFS_FS_OK;
}
/* One adaptive dependency scheduler: consume maximal free final ranges,
 * then open closed allocation cycles by evacuating a range into reusable
 * scratch. The dry run and actual execution share this exact algorithm.
 * Every direct move permanently places at least one slot; every cycle
 * opening makes at least one previously occupied goal available. */
static int fr_schedule(FatRelocPlan *p,const IfsFsHostRuntimeV2 *h,
                       uint8_t *fat,uint8_t *data,uint8_t *copy,uint64_t *moved)
{
    const uint32_t end=p->geometry.cluster_count+2u;
    uint32_t *goal=h->allocate(h->context,(size_t)end*sizeof(*goal));
    uint32_t *dest=h->allocate(h->context,(size_t)end*sizeof(*dest));
    uint8_t *after=fat?h->allocate(h->context,((uint32_t)p->geometry.sectors_per_fat*p->geometry.bytes_per_sector)):NULL;
    int rc=IFS_FS_NO_MEMORY;
    if(!goal || !dest || (fat && !after))goto done;
    memset(goal,0,(size_t)end*sizeof(*goal));
    for(uint32_t i=0u;i<p->file_count;++i){
        const FatRelocFile *f=&p->files[i];
        for(uint32_t j=0u;j<f->count;++j)goal[f->target+j]=(uint32_t)(f->first+j+1u);
    }
    for(;;){
        if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
        uint32_t best=0u,best_count=0u;
        uint32_t wrong=0u;
        /* Select the largest free final range. */
        for(uint32_t i=0u;i<p->file_count;++i){
            const FatRelocFile *f=&p->files[i];
            for(uint32_t j=0u;j<f->count;){
                uint32_t slot=f->first+j,target=f->target+j;
                if(p->slots[slot].cluster==target){++j;continue;}
                ++wrong;
                if(p->owner[target]){++j;continue;}
                uint32_t n=1u;
                while(j+n<f->count && !p->owner[target+n])++n;
                if(n>best_count){best=slot;best_count=n;}
                j+=n;
            }
        }
        if(!wrong){rc=IFS_FS_OK;goto done;}
        if(best_count){
            const FatRelocFile *f=&p->files[p->slots[best].file];
            uint32_t target=f->target+best-f->first;
            for(uint32_t j=0u;j<best_count;++j)dest[j]=(uint32_t)(target+j);
        }else{
            /* All goals are occupied: open a dependency cycle. Prefer
             * the largest consecutive unsettled range. */
            uint32_t free=0u;
            for(uint32_t c=2u;c<end;++c)
                if(!p->owner[c] && !goal[c])dest[free++]=(uint32_t)c;
            if(!free){rc=IFS_FS_NO_SPACE;goto done;}
            for(uint32_t i=0u;i<p->file_count;++i){
                const FatRelocFile *f=&p->files[i];
                for(uint32_t j=0u;j<f->count;){
                    uint32_t slot=f->first+j,src=p->slots[slot].cluster;
                    if(src==f->target+j || !goal[src]){++j;continue;}
                    uint32_t n=1u;
                    while(n<free && j+n<f->count &&
                          p->slots[slot+n].cluster!=f->target+j+n &&
                          goal[p->slots[slot+n].cluster])++n;
                    if(n>best_count){best=slot;best_count=n;}
                    j+=n;
                }
            }
            if(!best_count){rc=IFS_FS_CORRUPT;goto done;}
        }
        rc=fr_move_range(p,h,best,best_count,dest,fat,after,data,copy,moved);
        if(rc!=IFS_FS_OK)goto done;
    }
done:
    if(after)h->release(h->context,after);
    if(dest)h->release(h->context,dest);
    if(goal)h->release(h->context,goal);
    return rc;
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
    p->io_clusters=p->slot_count?p->slot_count:1u;
    const uint32_t budget=64u*1024u*1024u/unit;
    if(p->io_clusters>budget)p->io_clusters=budget;
    uint8_t *data=NULL;
    while(p->io_clusters && !(data=h->allocate(h->context,(size_t)p->io_clusters*unit)))
        p->io_clusters=p->io_clusters==1u?0u:(p->io_clusters+1u)/2u;
    int rc=IFS_FS_NO_MEMORY;
    if(!fat || !data)goto done;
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
    rc=fr_schedule(p,h,fat,data,data,moved);if(rc!=IFS_FS_OK)goto fault;
    if(attach(&io)!=0){rc=IFS_FS_IO_ERROR;goto fault;}
    p->executed=1;rc=IFS_FS_OK;goto done;
fault:
    /* Stop after a failed native update; the standard checker must
     * distinguish allocated orphans and mirror disagreement. */
    common_session.mutation_fault=1;
done:
    if(data)h->release(h->context,data);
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
/* An interrupted range splice can leave one detached chain. Preserve its
 * clusters under a new 8.3 name. Never free them, infer a missing live
 * link or change a reachable FAT entry. A second or ambiguous component
 * requires a separate offline repair. */
static int fr_bit(const uint8_t *map,uint32_t c)
{return (map[c/8u]>>(c%8u))&1u;}
static int fr_detached(const uint8_t *fat,const uint8_t *owned,uint32_t c)
{
    const uint32_t val=fr_entry(fat,c);
    return !fr_bit(owned,c) && val && (val<0x0ffffff0u || val>=0x0ffffff8u);
}
static int fr_orphan_root(const IfsFsHostRuntimeV2 *h,const IfsFat32Volume *g,
                          const uint8_t *fat,uint32_t *sector,uint32_t *offset,
                          uint8_t *dir)
{
    uint32_t current=g->root_cluster;
    const uint32_t bytes=g->bytes_per_sector;
    /* Do not overwrite deleted entries, grow the root or disturb LFN
     * chains. Require another native end marker after the new entry. */
    int lfn=0;
    for(uint32_t depth=0;depth<g->cluster_count;depth++){
        if(current<2 || current>=g->cluster_count+2u)return IFS_FS_CORRUPT;
        for(uint32_t j=0;j<g->cluster_bytes/bytes;j++){
            if(fr_cancel(h))return IFS_FS_BUSY;
            uint64_t address=fr_offset(g,current)/bytes+j;
            if(address>UINT32_MAX)return IFS_FS_UNSUPPORTED;
            *sector=(uint32_t)address;
            int rc=fat32_meta_read(h,g,*sector,dir);
            if(rc)return rc;
            for(uint32_t i=0;i<bytes;i+=32){
                if(!dir[i]){
                    if(lfn || i+32>=bytes || dir[i+32])return IFS_FS_NO_SPACE;
                    *offset=i;return IFS_FS_OK;
                }
                lfn=dir[i]!=0xe5u && dir[i+11u]==0x0fu;
            }
        }
        current=fr_entry(fat,current);
        if(current>=0x0ffffff8u)return IFS_FS_NO_SPACE;
    }
    return IFS_FS_CORRUPT;
}
static int fr_salvage(void *context,uint64_t *repaired)
{
    const IfsFsHostRuntimeV2 *h=&common_session.host;
    IfsFat32Volume g;
    int rc=fr_geometry(h,&g);if(rc)return rc;
    if(!common_writable() || !(h->capabilities&IFS_FS_HOST_DURABLE))return IFS_FS_ACCESS;
    const uint32_t limit=g.cluster_count+2u,width=g.bytes_per_sector;
    if(volume.n_fatent!=limit || volume.wflag||volume.dirbase!=g.root_cluster)return IFS_FS_CORRUPT;
    uint8_t sector[4096],root[4096];
    if((rc=fat32_meta_read(h,&g,0u,sector)))return rc;
    if(fat32_meta_u16(sector+40u)&0x80u)return IFS_FS_UNSUPPORTED;
    FatCheckV2 audit={0};
    audit.table.obj.fs=&volume;
    const uint32_t bytes=(limit+7u)/8u;
    uint8_t *fat=h->allocate(h->context,(size_t)limit*4u);
    uint8_t *incoming=h->allocate(h->context,bytes);
    audit.owned=h->allocate(h->context,bytes);
    rc=IFS_FS_NO_MEMORY;
    if(!fat||!incoming||!audit.owned)goto done;
    memset(audit.owned,0,bytes);memset(incoming,0,bytes);
    if((rc=check_mirrors(&audit))||(rc=check_enqueue(&audit,g.root_cluster)))goto done;
    for(uint32_t i=0;i<audit.queued;i++){
        if((rc=check_directory(&audit,audit.queue[i],g.cluster_bytes)))goto done;
    }
    if(audit.errors){rc=IFS_FS_CORRUPT;goto done;}
    rc=ifs_fs_host_read_bytes_v2(h,g.fat_offset,fat,limit*4u);
    if(rc)goto done;
    uint32_t lost=0,head=0,tail=0;
    for(uint32_t c=2;c<limit;c++){
        if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
        if(!fr_detached(fat,audit.owned,c))continue;
        lost++;
        uint32_t to=fr_entry(fat,c);
        if(to>=0x0ffffff8u)continue;
        if(to<2||to>=limit){rc=IFS_FS_CORRUPT;goto done;}
        if(fr_bit(audit.owned,to))continue;
        if(!fr_detached(fat,audit.owned,to)||fr_bit(incoming,to)){
            rc=IFS_FS_CORRUPT;goto done;
        }
        incoming[to/8u]|=(uint8_t)(1u<<(to%8u));
    }
    if(!lost || (uint64_t)lost*g.cluster_bytes>UINT32_MAX){rc=IFS_FS_CORRUPT;goto done;}
    for(uint32_t c=2;c<limit;c++)if(fr_detached(fat,audit.owned,c)&&!fr_bit(incoming,c)){
        if(head){rc=IFS_FS_CORRUPT;goto done;}
        head=c;
    }
    if(!head){rc=IFS_FS_CORRUPT;goto done;}
    tail=head;
    for(uint32_t i=1;i<lost;i++){
        tail=fr_entry(fat,tail);
        if(tail<2u||tail>=limit||!fr_detached(fat,audit.owned,tail)){
            rc=IFS_FS_CORRUPT;goto done;
        }
    }
    const uint32_t link=fr_entry(fat,tail);
    if(link<0x0ffffff8u&&(link<2||link>=limit||!fr_bit(audit.owned,link))){
        rc=IFS_FS_CORRUPT;goto done;
    }
    uint32_t root_sector=0,slot=0;
    rc=fr_orphan_root(h,&g,fat,&root_sector,&slot,root);if(rc)goto done;
    char path[]="/FILE0000.CHK";
    for(unsigned i=0;;i++){
        if(i>=10000){rc=IFS_FS_NO_SPACE;goto done;}
        for(unsigned j=0,k=i;j<4;j++,k/=10)path[8-j]=(char)('0'+k%10u);
        FILINFO found;
        FRESULT result=f_stat(path,&found);
        if(result==FR_NO_FILE)break;
        if(result!=FR_OK){rc=IFS_FS_IO_ERROR;goto done;}
    }
    if(fr_cancel(h)){rc=IFS_FS_BUSY;goto done;}
    IfsFatfsIo io=device;
    if(detach()!=0){rc=IFS_FS_IO_ERROR;goto done;}
    common_session.mutation_fault=1;
    if((rc=fr_invalidate_fsinfo(h,&g)))goto done;
    if(link<0x0ffffff8u){
        /* Terminate only the orphan's edge into a shared, live tail. */
        const uint32_t i=tail%(width/4u);
        for(uint32_t copy=g.fat_copies;copy>0;copy--){
            uint32_t at=(uint32_t)(g.fat_offset/width)+(copy-1u)*g.sectors_per_fat+tail/(width/4u);
            if((rc=fat32_meta_read(h,&g,at,sector)))goto done;
            if(fr_entry(sector,i)!=link){rc=IFS_FS_CORRUPT;goto done;}
            fr_set(sector,i,0x0fffffffu);
            if((rc=fat32_meta_write(h,&g,at,sector)))goto done;
            if((rc=fat32_meta_read(h,&g,at,sector)))goto done;
            if(fr_entry(sector,i)!=0x0fffffffu){rc=IFS_FS_IO_ERROR;goto done;}
        }
        if((rc=fat32_meta_flush(h)))goto done;
    }
    if((rc=fat32_meta_read(h,&g,root_sector,sector)))goto done;
    if(memcmp(root,sector,width)){rc=IFS_FS_CORRUPT;goto done;}
    uint8_t *entry=root+slot;
    memset(entry,0,32);memcpy(entry,path+1,8);memcpy(entry+8,"CHK",3);
    entry[11]=0x20;fr_dir_set(entry,head);fat32_meta_p32(entry+28,lost*g.cluster_bytes);
    if((rc=fat32_meta_write(h,&g,root_sector,root))||(rc=fat32_meta_flush(h))||
       (rc=fat32_meta_read(h,&g,root_sector,sector)))goto done;
    if(memcmp(root,sector,width)||attach(&io)!=0){rc=IFS_FS_IO_ERROR;goto done;}
    common_session.mutation_fault=0;
    uint64_t errors=0;
    rc=common_v2_check(context,0u,&errors);
    if(!rc&&errors)rc=IFS_FS_CORRUPT;
    if(!rc)*repaired=1;
    else common_session.mutation_fault=1;
done:
    if(audit.queue)h->release(h->context,audit.queue);
    if(audit.owned)h->release(h->context,audit.owned);
    if(incoming)h->release(h->context,incoming);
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
    if(rc!=IFS_FS_OK)return rc;
    return errors?fr_salvage(context,repaired):IFS_FS_OK;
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
