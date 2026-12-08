/* SPDX-License-Identifier: GPL-3.0-or-later
 * FAT32 native metadata helpers. Only original on-disk structures.
 */
#ifndef IFS_FAT32_NATIVE_METADATA_H
#define IFS_FAT32_NATIVE_METADATA_H
static uint32_t fat32_meta_u16(const uint8_t *p)
{return (uint32_t)p[0]|((uint32_t)p[1]<<8);}
static uint32_t fat32_meta_u32(const uint8_t *p)
{return fat32_meta_u16(p)|(fat32_meta_u16(p+2)<<16);}
static void fat32_meta_p16(uint8_t *p,uint32_t n)
{p[0]=(uint8_t)n;p[1]=(uint8_t)(n>>8);}
static void fat32_meta_p32(uint8_t *p,uint32_t n)
{fat32_meta_p16(p,n);fat32_meta_p16(p+2,n>>16);}
static int fat32_meta_read(const IfsFsHostRuntimeV2 *h,const IfsFat32Volume *g,
                   uint32_t sector,void *data)
{
    if(sector>=g->total_sectors)return IFS_FS_CORRUPT;
    return ifs_fs_host_read_bytes_v2(h,(uint64_t)sector*g->bytes_per_sector,
                                     data,g->bytes_per_sector);
}
static int fat32_meta_write(const IfsFsHostRuntimeV2 *h,const IfsFat32Volume *g,
                    uint32_t sector,const void *data)
{
    if(sector>=g->total_sectors)return IFS_FS_CORRUPT;
    return ifs_fs_host_write_bytes_v2(h,(uint64_t)sector*g->bytes_per_sector,
                                      data,g->bytes_per_sector);
}
static int fat32_meta_flush(const IfsFsHostRuntimeV2 *h)
{return h->flush(h->context)?IFS_FS_IO_ERROR:IFS_FS_OK;}
#endif
