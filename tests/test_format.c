/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <infiltratr/filesystem_module_v2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/random.h>
typedef struct {int fd;uint32_t sector;uint64_t bytes;unsigned writes,flushes,cut;} Media;
static int rd(void *ctx,uint64_t at,void *p,uint32_t n)
{
    Media *m=ctx;
    if(at%m->sector || n%m->sector || n>m->sector || at>m->bytes || n>m->bytes-at)return -1;
    return pread(m->fd,p,n,(off_t)at)==(ssize_t)n?0:-1;
}
static int wr(void *ctx,uint64_t at,const void *p,uint32_t n)
{
    Media *m=ctx;
    if(at%m->sector || n%m->sector || n>m->sector || at>m->bytes || n>m->bytes-at)return -1;
    ++m->writes;
    return pwrite(m->fd,p,n,(off_t)at)==(ssize_t)n?0:-1;
}
static int flush(void *ctx){Media *m=ctx;int rc=fsync(m->fd);return ++m->flushes==m->cut?-1:rc;}
static void *allocate(void *ctx,size_t n){(void)ctx;return malloc(n);}
static void release(void *ctx,void *p){(void)ctx;free(p);}
static int entropy(void *ctx,void *p,uint32_t n)
{(void)ctx;return getrandom(p,n,0)==(ssize_t)n?0:-1;}
#define CHECK(x) do {if(!(x)){fprintf(stderr,"SFS2 format line %d: %s\n",__LINE__,#x);goto done;}}while(0)
int main(int argc,char **argv)
{
    if(argc!=5)return 2;
    void *lib=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
    if(!lib){fprintf(stderr,"%s\n",dlerror());return 2;}
    IfsFsModuleApiEntryV2 get=NULL;
    void *symbol=dlsym(lib,IFS_FS_COMMON_EXPORT_V2);
    if(!symbol || sizeof(get)!=sizeof(symbol))return 2;
    memcpy(&get,&symbol,sizeof(get));
    const IfsFsModuleApiV2 *api=get();
    if(!ifs_fs_api_v2_valid(api,"sfs2"))return 2;
    const IfsFsCoreOpsV2 *core=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_CORE);
    const IfsFsVolumeOpsV2 *vol=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_VOLUME);
    if(!core || !vol || !vol->format)return 2;
    Media m={.sector=(uint32_t)strtoul(argv[4],NULL,10),.bytes=128ull*1024u*1024u};
    uint32_t variant=(uint32_t)strtoul(argv[3],NULL,10);
    m.fd=open(argv[2],O_CREAT|O_EXCL|O_NOFOLLOW|O_RDWR,0600);
    if(m.fd<0)return 2;
    int result=1;
    CHECK(ftruncate(m.fd,(off_t)m.bytes)==0);
    IfsFsHostRuntimeV2 h={
        .abi_version=IFS_FS_HOST_ABI_V2,.structure_bytes=sizeof(h),
        .capabilities=IFS_FS_HOST_EXCLUSIVE|IFS_FS_HOST_DURABLE,
        .volume_bytes=m.bytes,.logical_sector_bytes=m.sector,
        .physical_sector_bytes=m.sector,.maximum_transfer_bytes=m.sector,
        .context=&m,.read_at=rd,.write_at=wr,.flush=flush,
        .allocate=allocate,.release=release,.random_bytes=entropy
    },ro=h;
    ro.capabilities=IFS_FS_HOST_READ_ONLY;ro.write_at=NULL;ro.flush=NULL;
    CHECK(vol->format(&ro,variant,"NativeSFS",0u)==IFS_FS_ACCESS);
    CHECK(vol->format(&h,0u,"NativeSFS",0u)==IFS_FS_UNSUPPORTED);
    CHECK(vol->format(&h,variant,"Invalid:Name",0u)==IFS_FS_INVALID);
    CHECK(!m.writes);
    CHECK(vol->format(&h,variant,"NativeSFS",0u)==IFS_FS_OK);
    uint32_t detected=0;void *mount=NULL;
    IfsFsVolumeInfoV2 info={.structure_bytes=sizeof(info)};
    char name[128];
    IfsFsEntryV2 entry={.structure_bytes=sizeof(entry),.name=name,.name_capacity=sizeof(name)};
    CHECK(core->probe(&ro,&detected)==IFS_FS_OK && detected==variant);
    CHECK(core->mount(&ro,&mount,&info)==IFS_FS_OK && mount);
    CHECK(info.variant==variant && info.total_bytes==m.bytes &&
          info.free_bytes==m.bytes-36u*4096u);
    const IfsFsAllocationOpsV2 *allocation=(const void*)ifs_fs_group_v2(api,IFS_FS_GROUP_ALLOCATION);
    CHECK(allocation && allocation->map);
    uint64_t at=0u,unknown=0u,free_bytes=0u,allocated=0u;
    for(;;) {
        IfsFsAllocationRangeV2 page[2]={{0}};
        uint32_t count=99u;uint64_t next=at;
        int rc=allocation->map(mount,at,page,2u,&count);
        CHECK(ifs_fs_allocation_page_v2_valid(m.bytes,at,rc,page,2u,count,&next,&unknown));
        if(rc==IFS_FS_END)break;
        for(uint32_t i=0;i<count;++i) {
            if(page[i].state==IFS_FS_SPACE_FREE)free_bytes+=page[i].length;
            else {CHECK(page[i].state==IFS_FS_SPACE_ALLOCATED);allocated+=page[i].length;}
        }
        CHECK(next>at);at=next;
    }
    CHECK(at==m.bytes && !unknown && free_bytes==info.free_bytes &&
          allocated==36u*4096u && free_bytes+allocated==m.bytes);
    char label[32];
    uint32_t label_bytes=0;
    CHECK(vol->label && vol->label(mount,label,sizeof(label),&label_bytes)==IFS_FS_OK &&
          label_bytes==9u && !strcmp(label,"NativeSFS"));
    CHECK(core->stat(mount,"/",&entry)==IFS_FS_OK && entry.type==IFS_FS_ENTRY_DIRECTORY);
    CHECK(core->directory_entry(mount,"/",0u,&entry)==IFS_FS_OK && !strcmp(name,".recycled"));
    CHECK(core->directory_entry(mount,"/",1u,&entry)==IFS_FS_END);
    CHECK(core->stat(mount,"/.recycled",&entry)==IFS_FS_OK && entry.type==IFS_FS_ENTRY_DIRECTORY);
    CHECK(vol->format(&h,variant,"NativeSFS",0u)==IFS_FS_BUSY);
    CHECK(core->create(mount,"/x",IFS_FS_ENTRY_FILE)==IFS_FS_ACCESS);
    CHECK(core->write(mount,"/x",0,"x",1)==IFS_FS_ACCESS);
    CHECK(core->unmount(mount)==IFS_FS_OK);
    int opened=core->mount(&h,&mount,&info);
    if(opened)fprintf(stderr,"Offline mount returned %d\n",opened);
    CHECK(opened==IFS_FS_OK&&mount);
    void *other=NULL;
    CHECK(core->mount(&ro,&other,&info)==IFS_FS_BUSY&&!other);
    /* UTF-8 at the API, native single-byte names in the object table. */
    CHECK(core->create(mount,"/caf\xc3\xa9",IFS_FS_ENTRY_FILE)==0);
    CHECK(core->create(mount,"/CAF\xc3\x89",IFS_FS_ENTRY_FILE)==IFS_FS_EXISTS);
    CHECK(core->write(mount,"/CAF\xc3\x89",0,"saved",5)==0);
    CHECK(core->rename(mount,"/caf\xc3\xa9","/sm\xc3\xb6r")==0);
    CHECK(core->unmount(mount)==0);
    CHECK(core->mount(&h,&mount,&info)==0);
    char saved[5];
    CHECK(core->read(mount,"/SM\xc3\x96R",0,saved,5)==0&&!memcmp(saved,"saved",5));
    CHECK(core->remove(mount,"/sm\xc3\xb6r")==0);
    CHECK(core->create(mount,"/bad\xc2\x9f",IFS_FS_ENTRY_FILE)!=0);
    CHECK(core->create(mount,"/bad\xc3",IFS_FS_ENTRY_FILE)!=0);
    CHECK(core->create(mount,"/bad\xe2\x82\xac",IFS_FS_ENTRY_FILE)!=0);
    char edge[218]="/";
    for(unsigned i=0;i<108;i++){edge[1+2*i]=(char)0xc3;edge[2+2*i]=(char)0xa9;}
    CHECK(core->create(mount,edge,IFS_FS_ENTRY_FILE)!=0);
    edge[215]=0;
    CHECK(core->create(mount,edge,IFS_FS_ENTRY_FILE)==0);
    CHECK(core->remove(mount,edge)==0);
    CHECK(core->create(mount,"/ONE",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    CHECK(core->create(mount,"/one",IFS_FS_ENTRY_FILE)==IFS_FS_EXISTS);
    CHECK(core->create(mount,"/TWO",IFS_FS_ENTRY_FILE)==IFS_FS_OK);
    unsigned char payload[9107],check[9107];
    for(unsigned i=0;i<sizeof(payload);i++)payload[i]=(unsigned char)(i*17u+1);
    CHECK(core->write(mount,"/ONE",0,payload,4096)==0);
    CHECK(core->write(mount,"/TWO",0,payload,4096)==0);
    CHECK(core->write(mount,"/one",4096,payload+4096,sizeof(payload)-4096)==0);
    CHECK(core->write(mount,"/one",4095,"xy",2)==0);
    memcpy(payload+4095,"xy",2);
    CHECK(core->read(mount,"/ONE",0,check,sizeof(check))==0&&!memcmp(payload,check,sizeof(check)));
    const IfsFsDefragOpsV2 *d=(const void *)ifs_fs_group_v2(api,IFS_FS_GROUP_DEFRAG);
    uint64_t changed=99;
    CHECK(d&&vol->check(mount,0,&changed)==0&&changed==0);
    void *plan=NULL;CHECK(d->plan(mount,"/",10,&plan)==0&&plan);
    CHECK(core->write(mount,"/ONE",0,"x",1)==IFS_FS_BUSY);
    m.flushes=0;m.cut=3;
    CHECK(d->execute(mount,plan,&changed)==IFS_FS_IO_ERROR&&m.flushes==3);
    d->release_plan(mount,plan);m.cut=0;
    CHECK(core->unmount(mount)==0);
    CHECK(core->mount(&ro,&mount,&info)!=0&&!mount);
    unsigned char pointer[4];CHECK(pread(m.fd,pointer,4,4*4096+12)==4);
    off_t log=(off_t)(((uint32_t)pointer[0]<<24)|((uint32_t)pointer[1]<<16)|
                        ((uint32_t)pointer[2]<<8)|pointer[3])*4096;
    CHECK(log>33*4096&&(uint64_t)log<m.bytes);
    unsigned char fault;CHECK(pread(m.fd,&fault,1,log+112)==1);fault^=1;
    CHECK(pwrite(m.fd,&fault,1,log+112)==1);
    unsigned before=m.writes;
    CHECK(core->mount(&h,&mount,&info)==IFS_FS_CORRUPT&&!mount&&before==m.writes);
    fault^=1;CHECK(pwrite(m.fd,&fault,1,log+112)==1);
    CHECK(core->mount(&h,&mount,&info)==0);
    CHECK(d->recover(mount,0,&changed)==0&&changed==1);
    CHECK(d->recover(mount,0,&changed)==0&&changed==0);
    CHECK(d->plan(mount,"/",10,&plan)==0&&d->execute(mount,plan,&changed)==0);
    CHECK(d->verify(mount,plan)==0);d->release_plan(mount,plan);
    CHECK(core->unmount(mount)==0&&core->mount(&ro,&mount,&info)==0);
    CHECK(core->read(mount,"/ONE",0,check,sizeof(check))==0&&!memcmp(payload,check,sizeof(check)));
    CHECK(vol->check(mount,0,&changed)==0&&!changed&&core->unmount(mount)==0);
    unsigned char primary[4096],alternate[4096];
    CHECK(pread(m.fd,primary,sizeof(primary),0)==(ssize_t)sizeof(primary));
    CHECK(pread(m.fd,alternate,sizeof(alternate),(off_t)(m.bytes-4096u))==(ssize_t)sizeof(alternate));
    CHECK(!memcmp(primary,alternate,4u));
    CHECK(!memcmp(primary+12u,alternate+12u,sizeof(primary)-12u));
    CHECK(vol->format(&h,variant,"Caf\xc3\xa9",0u)==IFS_FS_OK);
    CHECK(core->mount(&ro,&mount,&info)==0);
    CHECK(vol->label(mount,label,sizeof(label),&label_bytes)==0&&label_bytes==5u);
    CHECK(!strcmp(label,"Caf\xc3\xa9")&&core->unmount(mount)==0);
    /* Exercise a real nested namespace along with file allocation,
     * subtree relocation, failed publication and admin slot reuse. */
    {
        CHECK(!vol->format(&h,variant,"Folders",0));
        CHECK(!core->mount(&h,&mount,&info));
        CHECK(!core->create(mount,"/Src",IFS_FS_ENTRY_DIRECTORY));
        CHECK(!core->create(mount,"/Src/Bin",IFS_FS_ENTRY_DIRECTORY));
        CHECK(!core->create(mount,"/Boot",IFS_FS_ENTRY_DIRECTORY));
        CHECK(!core->create(mount,"/Src/Bin/App",IFS_FS_ENTRY_FILE));
        CHECK(!core->write(mount,"/src/bin/app",0,payload,4096));
        CHECK(!core->create(mount,"/Boot/App",IFS_FS_ENTRY_FILE));
        CHECK(!core->write(mount,"/Boot/App",0,payload,4096));
        CHECK(!core->write(mount,"/src/bin/app",4096,payload+4096,sizeof(payload)-4096));
        before=m.writes;
        CHECK(core->create(mount,"/sRC/BIN/App",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_EXISTS);
        CHECK(core->rename(mount,"/src","/src/bin/loop")==IFS_FS_INVALID);
        CHECK(core->rename(mount,"/src/bin","/boot/app")==IFS_FS_EXISTS);
        CHECK(core->remove(mount,"/src")==IFS_FS_BUSY);
        CHECK(core->truncate(mount,"/src/bin",512)==IFS_FS_INVALID);
        CHECK(core->write(mount,"/src/bin",0,payload,1)==IFS_FS_INVALID);
        CHECK(core->create(mount,"/bad/x",IFS_FS_ENTRY_FILE)==IFS_FS_NOT_FOUND);
        CHECK(core->create(mount,"/boot/../x",IFS_FS_ENTRY_FILE)==IFS_FS_INVALID);
        CHECK(core->create(mount,"/.RECYCLED",IFS_FS_ENTRY_DIRECTORY)==IFS_FS_EXISTS);
        CHECK(before==m.writes);
        CHECK(!d->plan(mount,"/src",10,&plan));
        CHECK(!d->execute(mount,plan,&changed)&&changed==sizeof(payload));
        CHECK(!d->verify(mount,plan));d->release_plan(mount,plan);
        m.flushes=0;m.cut=3;
        CHECK(core->rename(mount,"/src/bin","/Boot/Tools")==IFS_FS_IO_ERROR);
        CHECK(m.flushes==3);m.cut=0;
        CHECK(!core->unmount(mount));
        CHECK(core->mount(&ro,&mount,&info)!=IFS_FS_OK&&!mount);
        CHECK(!core->mount(&h,&mount,&info));
        CHECK(!d->recover(mount,0,&changed)&&changed==1);
        CHECK(!d->recover(mount,0,&changed)&&changed==0);
        CHECK(core->stat(mount,"/src/bin",&entry)==IFS_FS_NOT_FOUND);
        CHECK(!core->read(mount,"/boot/tools/app",0,check,sizeof(check)));
        CHECK(!memcmp(check,payload,sizeof(payload)));
        CHECK(!core->remove(mount,"/src"));
        CHECK(!core->remove(mount,"/Boot/app"));
        CHECK(!core->create(mount,"/boot/Caf\xc3\xa9",IFS_FS_ENTRY_DIRECTORY));
        CHECK(!core->rename(mount,"/boot/tools/App","/boot/CAF\xc3\x89/FILE"));
        CHECK(!core->truncate(mount,"/boot/caf\xc3\xa9/file",4096));
        CHECK(!core->write(mount,"/boot/caf\xc3\xa9/file",4096,payload+4096,sizeof(payload)-4096));
        CHECK(!core->remove(mount,"/boot/tools"));
        CHECK(!core->unmount(mount));
        CHECK(!core->mount(&ro,&mount,&info));
        CHECK(!core->directory_entry(mount,"/boot",0,&entry)&&entry.type==IFS_FS_ENTRY_DIRECTORY);
        CHECK(!strcmp(name,"Caf\xc3\xa9")&&core->directory_entry(mount,"/boot",1,&entry)==IFS_FS_END);
        CHECK(!core->read(mount,"/boot/CAF\xc3\x89/file",0,check,sizeof(check)));
        CHECK(!memcmp(check,payload,sizeof(payload)));
        CHECK(!vol->check(mount,0,&changed)&&!changed);
        CHECK(!core->unmount(mount));
        unsigned char raw[32];
        CHECK(pread(m.fd,raw,32,4096)==32&&raw[28]==0xfe&&raw[31]==15);
        CHECK(pread(m.fd,raw,32,32*4096)==32&&!memcmp(raw,"HTAB",4));
        CHECK(pread(m.fd,raw,32,31*4096)==32&&!memcmp(raw,"OBJC",4));
        CHECK(pread(m.fd,&fault,1,31*4096+15)==1);fault^=1;
        CHECK(pwrite(m.fd,&fault,1,31*4096+15)==1);
        before=m.writes;
        CHECK(core->mount(&h,&mount,&info)==IFS_FS_CORRUPT&&!mount&&before==m.writes);
        fault^=1;CHECK(pwrite(m.fd,&fault,1,31*4096+15)==1);
        CHECK(!core->mount(&h,&mount,&info));
        CHECK(!core->remove(mount,"/boot/caf\xc3\xa9/file"));
        CHECK(!core->remove(mount,"/boot/caf\xc3\xa9"));
        CHECK(!core->remove(mount,"/boot"));
        CHECK(!vol->check(mount,0,&changed)&&!changed);
        /* Fill every optional slot with an empty directory hash, then
         * require a child block. Refusal cannot publish a partial tree. */
        char dirpath[]="/dirA";
        for(unsigned j=0;j<25;j++){
            dirpath[4]=(char)('A'+j);
            CHECK(!core->create(mount,dirpath,IFS_FS_ENTRY_DIRECTORY));
        }
        before=m.writes;
        CHECK(core->create(mount,"/dirA/child",IFS_FS_ENTRY_FILE)==IFS_FS_NO_SPACE);
        CHECK(before==m.writes);
        CHECK(!core->remove(mount,"/dirY"));
        CHECK(!core->create(mount,"/dirA/child",IFS_FS_ENTRY_FILE));
        CHECK(!vol->check(mount,0,&changed)&&!changed);
        CHECK(!core->unmount(mount));
        puts("Nested directory indices, cross-parent transaction replay, subtree relocation and slot reuse PASS");
    }
    /* Span three root containers and two child containers. Long names
     * force actual OBJC links even with the larger of the two capacities. */
    {
        char paths[105][120];
        unsigned char head[24],tail[24];
        CHECK(!vol->format(&h,variant,"Chains",0));
        CHECK(!core->mount(&h,&mount,&info));
        CHECK(!core->create(mount,"/Sub",IFS_FS_ENTRY_DIRECTORY));
        for(unsigned i=0;i<105;i++){
            unsigned prefix=i<68?1u:5u;
            memcpy(paths[i],i<68?"/":"/Sub/",prefix);
            char *p=paths[i]+prefix;
            memset(p,'x',107);p[107]=0;
            p[0]=(char)('A'+i/26);p[1]=(char)('A'+i%26);
            CHECK(!core->create(mount,paths[i],IFS_FS_ENTRY_FILE));
        }
        CHECK(!core->write(mount,paths[67],0,payload,sizeof payload));
        CHECK(!core->write(mount,paths[104],0,payload,4096));
        CHECK(!vol->check(mount,0,&changed)&&!changed);
        CHECK(!core->unmount(mount));
        CHECK(!core->mount(&ro,&mount,&info));
        CHECK(!core->directory_entry(mount,"/",69,&entry)&&!strcmp(name,paths[67]+1));
        CHECK(core->directory_entry(mount,"/",70,&entry)==IFS_FS_END);
        CHECK(!core->directory_entry(mount,"/sub",36,&entry)&&!strcmp(name,paths[104]+5));
        CHECK(core->directory_entry(mount,"/sub",37,&entry)==IFS_FS_END);
        CHECK(!core->read(mount,paths[67],0,check,sizeof check)&&!memcmp(payload,check,sizeof check));
        CHECK(!core->unmount(mount));
        unsigned block=7,prev=0;
        for(unsigned j=0;j<3;j++){
            CHECK(pread(m.fd,head,24,(off_t)block*4096)==24);
            CHECK(!memcmp(head,"OBJC",4)&&head[11]==block&&head[15]==1);
            CHECK(!(head[20]|head[21]|head[22])&&head[23]==prev);
            CHECK(!(head[16]|head[17]|head[18]));
            if(j<2){
                CHECK(head[19]>=8&&head[19]<=32);
                prev=block;block=head[19];
            }else CHECK(!head[19]);
        }
        /* Exchange complete words to preserve the native checksum while
         * breaking the backlink. Refuse the volume without touching it. */
        memcpy(tail,head,24);
        memcpy(tail+16,head+20,4);memcpy(tail+20,head+16,4);
        CHECK(pwrite(m.fd,tail,24,(off_t)block*4096)==24);
        before=m.writes;
        CHECK(core->mount(&h,&mount,&info)==IFS_FS_CORRUPT&&!mount&&before==m.writes);
        CHECK(pwrite(m.fd,head,24,(off_t)block*4096)==24);
        CHECK(!core->mount(&h,&mount,&info));
        m.flushes=0;m.cut=3;
        CHECK(core->rename(mount,paths[67],"/Sub/Moved")==IFS_FS_IO_ERROR);
        m.cut=0;
        CHECK(!core->unmount(mount));
        CHECK(!core->mount(&h,&mount,&info));
        CHECK(!d->recover(mount,0,&changed)&&changed==1);
        CHECK(!d->recover(mount,0,&changed)&&!changed);
        CHECK(core->stat(mount,paths[67],&entry)==IFS_FS_NOT_FOUND);
        CHECK(!core->read(mount,"/sub/moved",0,check,sizeof check)&&!memcmp(payload,check,sizeof check));
        CHECK(!d->plan(mount,"/Sub",10,&plan));
        CHECK(!d->execute(mount,plan,&changed)&&!d->verify(mount,plan));
        d->release_plan(mount,plan);
        for(unsigned i=0;i<105;i++)if(i!=67&&i!=104)CHECK(!core->remove(mount,paths[i]));
        CHECK(!vol->check(mount,0,&changed)&&!changed);
        CHECK(!core->unmount(mount));
        CHECK(pread(m.fd,head,24,7*4096)==24&&!(head[16]|head[17]|head[18]|head[19]));
        CHECK(!core->mount(&ro,&mount,&info));
        CHECK(!core->read(mount,paths[104],0,check,4096)&&!memcmp(payload,check,4096));
        CHECK(!core->read(mount,"/Sub/Moved",0,check,sizeof check)&&!memcmp(payload,check,sizeof check));
        CHECK(!core->unmount(mount));
        puts("Root and nested OBJC growth, back-links, replay, relocation and collapse PASS");
    }
    /* Alternate the ownership of consecutive blocks. The write which
     * first exceeds one BNDC leaf fails after TRFA is made durable. */
    {
        enum { STRIDE=16, CAPACITY=(4096-16)/STRIDE };
        static const char *const names[]={"/ALPHA","/BETA"};
        unsigned char record[4096],observed[4096],header[32];
        CHECK(vol->format(&h,variant,"Tree",0)==IFS_FS_OK);
        CHECK(core->mount(&h,&mount,&info)==IFS_FS_OK);
        CHECK(!core->create(mount,names[0],IFS_FS_ENTRY_FILE));
        CHECK(!core->create(mount,names[1],IFS_FS_ENTRY_FILE));
        for(unsigned i=0;i<=2*CAPACITY;i++){
            for(unsigned j=0;j<sizeof record;j++)record[j]=(unsigned char)(i*59u+j+(i>>8));
            if(i==CAPACITY){m.flushes=0;m.cut=3;}
            int rc=core->write(mount,names[i%2],(uint64_t)(i/2)*4096,record,sizeof record);
            if(i!=CAPACITY){CHECK(rc==IFS_FS_OK);continue;}
            CHECK(rc==IFS_FS_IO_ERROR&&m.flushes==3);m.cut=0;
            CHECK(!core->unmount(mount));
            CHECK(core->mount(&ro,&mount,&info)!=IFS_FS_OK&&!mount);
            CHECK(!core->mount(&h,&mount,&info));
            CHECK(!d->recover(mount,0,&changed)&&changed==1);
            CHECK(!d->recover(mount,0,&changed)&&!changed);
            CHECK(!vol->check(mount,0,&changed)&&!changed);
        }
        CHECK(!core->unmount(mount));
        CHECK(pread(m.fd,header,32,5*4096)==32);
        CHECK(!memcmp(header,"BNDC",4)&&header[12]==0&&header[13]==3&&header[14]==0&&header[15]==8);
        CHECK(!memcmp(header+16,"\0\0\0\0\0\0\0\10",8));
        CHECK(pread(m.fd,header,32,4096)==32&&header[28]==0xff&&header[29]==0xc0);
        /* A corrupt middle child must stop updates before any writes. */
        const off_t bad_byte=9*4096+57;
        unsigned char saved;
        CHECK(pread(m.fd,&saved,1,bad_byte)==1);
        unsigned char bad=(unsigned char)(saved^128u);
        CHECK(pwrite(m.fd,&bad,1,bad_byte)==1);
        before=m.writes;
        CHECK(core->mount(&h,&mount,&info)==IFS_FS_CORRUPT&&!mount&&before==m.writes);
        CHECK(pwrite(m.fd,&saved,1,bad_byte)==1);
        /* Directory hashes and containers share the administration
         * area with three live extent leaves. Keep every file readable. */
        CHECK(!core->mount(&h,&mount,&info));
        CHECK(!core->create(mount,"/Deep",IFS_FS_ENTRY_DIRECTORY));
        CHECK(!core->rename(mount,names[0],"/Deep/Alpha"));
        CHECK(!vol->check(mount,0,&changed)&&!changed);
        CHECK(!core->unmount(mount));
        CHECK(pread(m.fd,header,32,4096)==32&&header[28]==0xff&&header[29]==0xc0&&header[31]==3);
        CHECK(!core->mount(&h,&mount,&info));
        CHECK(!core->read(mount,"/deep/alpha",0,observed,sizeof observed));
        for(unsigned j=0;j<sizeof observed;j++)CHECK(observed[j]==(unsigned char)j);
        CHECK(!core->rename(mount,"/Deep/Alpha",names[0]));
        CHECK(!core->remove(mount,"/Deep"));
        CHECK(!core->unmount(mount));
        for(unsigned pass=0;pass<2;pass++){
            CHECK(!core->mount(&ro,&mount,&info));
            CHECK(!vol->check(mount,0,&changed)&&!changed);
            for(unsigned i=0;i<=2*CAPACITY;i++){
                CHECK(!core->read(mount,names[i%2],(uint64_t)(i/2)*4096,observed,sizeof observed));
                for(unsigned j=0;j<sizeof observed;j++)CHECK(observed[j]==(unsigned char)(i*59u+j+(i>>8)));
            }
            CHECK(!core->unmount(mount));
            if(!pass){
                CHECK(!core->mount(&h,&mount,&info));
                plan=NULL;
                CHECK(!d->plan(mount,"/",10,&plan)&&plan);
                CHECK(!d->execute(mount,plan,&changed)&&changed==(uint64_t)(2*CAPACITY+1)*4096);
                CHECK(!d->verify(mount,plan));d->release_plan(mount,plan);
                CHECK(!core->unmount(mount));
                CHECK(pread(m.fd,header,32,5*4096)==32);
                CHECK(header[12]==0&&header[13]==2&&header[14]==1&&header[15]==STRIDE);
                CHECK(pread(m.fd,header,32,4096)==32&&header[28]==0xfe&&!header[29]&&!header[30]&&!header[31]);
            }
        }
        puts("BNDC split, replay, three leaves, relocation and collapse PASS");
    }
    puts("SFS2 format, allocation, recycled directory and root copies PASS");
    result=0;
done:
    close(m.fd);dlclose(lib);
    if(result)unlink(argv[2]);
    return result;
}
