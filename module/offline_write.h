/* SPDX-License-Identifier: GPL-3.0-or-later */
typedef struct {unsigned node,start,blocks,gap,move;uint64_t size;} Placement;
typedef struct {unsigned count,done;uintptr_t token;Placement files[FILE_MAX];} Schedule;
static uintptr_t plan_serial;
static int offline_mount(const IfsFsHostRuntimeV2 *h,void **handle,IfsFsVolumeInfoV2 *info)
{
    if(!h||!handle||!info||info->structure_bytes<sizeof(*info))return IFS_FS_INVALID;
    *handle=NULL;
    if(!ifs_fs_host_v2_valid(h))return IFS_FS_INVALID;
    int writing=!(h->capabilities&IFS_FS_HOST_READ_ONLY),busy=0;
    ifs_fs_ro_sessions_lock_v2(&sessions);
    for(unsigned i=0;i<IFS_FS_RO_MAX_SESSIONS_V2;i++)
        if(readers[i].cookie&&(writing||readers[i].offline))busy=1;
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    if(busy)return IFS_FS_BUSY;
    if(!writing)return mount_impl(h,handle,info);
    Medium *m=NULL;int rc=open_medium(h,1,&m);if(rc)return rc;
    IfsFsVolumeInfoV2 measured={.structure_bytes=sizeof(measured),.block_bytes=B,
        .variant=FMT_BLOCK,.total_bytes=h->volume_bytes,.free_bytes=(uint64_t)m->free*B,
        .max_name_bytes=107};
    void *token=NULL;
    rc=ifs_fs_ro_session_open_v2(&sessions,&measured,&token,info);
    if(!rc){
        ifs_fs_ro_sessions_lock_v2(&sessions);
        for(unsigned i=0;i<IFS_FS_RO_MAX_SESSIONS_V2;i++)if(sessions.slots[i].cookie==(uintptr_t)token){
            Sfs2Session *s=readers+i;
            size_t n=h->structure_bytes<sizeof(*h)?h->structure_bytes:sizeof(*h);
            memset(s,0,sizeof(*s));memcpy(&s->reader.host,h,n);
            s->reader.host.structure_bytes=(uint32_t)n;
            s->reader.block_bytes=B;s->reader.total_blocks=m->total;
            s->reader.object_root=2;s->reader.extent_root=5;s->bitmap_base=FMT_BITMAP;
            s->offline=1;s->dirty=m->interrupted;s->cookie=(uintptr_t)token;
            *handle=token;break;
        }
        ifs_fs_ro_sessions_unlock_v2(&sessions);
    }
    discard_memory(h,m);return rc;
}
/* Session pins exclude unmount and readers while a transaction is being
 * prepared or published. Host callbacks never run under the registry lock. */
static int pin(void *handle,unsigned writing,unsigned recover,Sfs2Session **out)
{
    if(!handle)return IFS_FS_INVALID;
    int rc=IFS_FS_INVALID;*out=NULL;
    ifs_fs_ro_sessions_lock_v2(&sessions);
    for(unsigned i=0;i<IFS_FS_RO_MAX_SESSIONS_V2;i++)if(readers[i].cookie==(uintptr_t)handle){
        Sfs2Session *s=readers+i;
        if(writing&&!s->offline)rc=IFS_FS_ACCESS;
        else if(s->active||s->updating||(s->dirty&&!recover))rc=IFS_FS_BUSY;
        else{s->updating=1;*out=s;rc=IFS_FS_OK;}
        break;
    }
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    return rc;
}
static int unpin(Sfs2Session *s,Medium *m,int rc)
{
    const IfsFsHostRuntimeV2 *h=&s->reader.host;
    uint64_t bytes=m?(uint64_t)m->free*B:0;
    int valid=m&&!rc;
    discard_memory(h,m);
    ifs_fs_ro_sessions_lock_v2(&sessions);
    if(valid)sessions.slots[s-readers].info.free_bytes=bytes;
    s->updating=0;
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    return rc;
}
static Medium *duplicate(const Medium *m)
{
    size_t bytes=sizeof(*m)+(FMT_BITMAP+m->maps)*B;
    Medium *q=m->host->allocate(m->host->context,bytes);
    if(q)memcpy(q,m,bytes);
    return q;
}
static int submit(Sfs2Session *s,Medium *m,Medium *next)
{
    int rc=commit_sfs(next,m);
    if(!rc)memcpy(m,next,sizeof(*m)+(FMT_BITMAP+m->maps)*B);
    else if(rc==IFS_FS_IO_ERROR)s->dirty=1;
    discard_memory(m->host,next);return rc;
}
static int sfs_check(void *handle,uint32_t flags,uint64_t *errors)
{
    if(!errors||flags)return IFS_FS_INVALID;
    *errors=0;Sfs2Session *s;int rc=pin(handle,0,0,&s);if(rc)return rc;
    Medium *m=NULL;rc=open_medium(&s->reader.host,0,&m);
    if(rc==IFS_FS_CORRUPT)*errors=1;
    return unpin(s,m,rc);
}
static int sfs_recover(void *handle,uint32_t flags,uint64_t *count)
{
    if(!count||flags)return IFS_FS_INVALID;
    *count=0;Sfs2Session *s;int rc=pin(handle,1,1,&s);if(rc)return rc;
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(&s->reader.host,2,&m);
    if(!rc){*count=m->interrupted;s->dirty=0;}
    return unpin(s,m,rc);
}
static int sfs_sync(void *handle)
{
    Sfs2Session *s;int rc=pin(handle,1,0,&s);if(rc)return rc;
    IfsFsHostRuntimeV2 *h=&s->reader.host;
    return unpin(s,NULL,h->flush(h->context)?IFS_FS_IO_ERROR:IFS_FS_OK);
}
static int safe_name(const char *path,char name[108],unsigned *n)
{
    if(!path||path[0]!='/'||!path[1])return IFS_FS_INVALID;
    int rc=native_component(path+1,name,107u,n);
    if(rc)return rc;
    if((*n==1&&name[0]=='.')||(*n==2&&name[0]=='.'&&name[1]=='.'))return IFS_FS_INVALID;
    return IFS_FS_OK;
}
static int sfs_new(void *handle,const char *path,uint32_t type)
{
    if(type!=IFS_FS_ENTRY_FILE)return IFS_FS_UNSUPPORTED;
    char name[108];unsigned n;int rc=safe_name(path,name,&n);if(rc)return rc;
    Sfs2Session *s;rc=pin(handle,1,0,&s);if(rc)return rc;
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(&s->reader.host,0,&m);
    if(rc)return unpin(s,m,rc);
    if(equal_name((const uint8_t *)".recycled",name)||lookup_regular(m,name)>=0)
        return unpin(s,m,IFS_FS_EXISTS);
    if(m->files==FILE_MAX||m->end+RECORD+n+2>B)return unpin(s,m,IFS_FS_NO_SPACE);
    Medium *next=duplicate(m);if(!next)return unpin(s,m,IFS_FS_NO_MEMORY);
    unsigned node=7+m->files;
    fmt_object(next->blocks[7]+m->end,node,15,0,0,longword(m->blocks[2]+B-24),0,name);
    index_entry(next->blocks[3],next->blocks[6],node,name);
    rc=submit(s,m,next);
    return unpin(s,m,rc);
}
/* The extent chain follows file offsets, but every BNDC is ordered by
 * physical key. Sort the encoded native records in bounded heap memory. */
static void exchange_extent(uint8_t *a,uint8_t *b)
{
    uint8_t tmp[STRIDE];
    memcpy(tmp,a,STRIDE);memcpy(a,b,STRIDE);memcpy(b,tmp,STRIDE);
}
static void sift_extent(uint8_t (*records)[STRIDE],unsigned i,unsigned n)
{
    while(i<n/2){
        unsigned child=2*i+1;
        if(child+1<n&&longword(records[child])<longword(records[child+1]))child++;
        if(longword(records[i])>=longword(records[child]))break;
        exchange_extent(records[i],records[child]);i=child;
    }
}
static void pack_tree(Medium *m,unsigned entries)
{
    uint8_t (*records)[STRIDE]=m->scratch.records;
    for(unsigned i=entries/2;i;i--)sift_extent(records,i-1,entries);
    for(unsigned i=entries;i>1;i--){
        exchange_extent(records[0],records[i-1]);sift_extent(records,0,i-1);
    }
    uint8_t *root=m->blocks[5];
    fmt_header(root,block_id(5),5);
    uint32_t bits=UINT32_C(0xfe000000);
    if(entries<=LEAF_MAX){
        fmt16(root+12,entries);root[14]=1;root[15]=STRIDE;
        memcpy(root+16,records,entries*STRIDE);
    }else{
        unsigned count=(entries+LEAF_MAX-1)/LEAF_MAX;
        fmt16(root+12,count);root[15]=8;
        /* Distribute the remainder across the first leaves to avoid a
         * sparsely populated final node after crossing a split boundary. */
        unsigned at=0;
        for(unsigned i=0;i<count;i++){
            unsigned own=FIRST_LEAF+i,n=entries/count+(i<entries%count);
            uint8_t *leaf=m->blocks[own];
            fmt_header(leaf,block_id(5),own);
            fmt16(leaf+12,n);leaf[14]=1;leaf[15]=STRIDE;
            memcpy(leaf+16,records+at,n*STRIDE);
            fmt32(root+16+8*i,i?longword(leaf+16):0u);
            fmt32(root+20+8*i,own);
            bits|=admin_bit(own);at+=n;
        }
    }
    fmt32(m->blocks[1]+28,bits);
}
static int rebuild_tree(Medium *m,unsigned change,const Span *replacement,unsigned nr,uint64_t size)
{
    unsigned entries=0;
    for(unsigned i=0;i<m->files;i++){
        const Regular *f=m->file+i;
        const Span *spans=i==change?replacement:m->runs+f->first;
        unsigned count=i==change?nr:f->number;
        if(count>RUN_MAX-entries)return IFS_FS_NO_SPACE;
        uint8_t *obj=m->blocks[7]+f->pos;fmt32(obj+12,count?spans[0].key:0);
        if(i==change){fmt32(obj+16,(uint32_t)(size>>16));fmt16(obj+20,(unsigned)size);}
        for(unsigned j=0;j<count;j++){
            Span r=spans[j];
            if(STRIDE==14&&r.n>65535)return IFS_FS_UNSUPPORTED;
            uint8_t *pos=m->scratch.records[entries++];
            fmt32(pos,r.key);fmt32(pos+4,j+1<count?spans[j+1].key:0);
            fmt32(pos+8,j?spans[j-1].key:f->node|UINT32_C(0x80000000));
            fmt32(pos+12,r.n);
        }
    }
    pack_tree(m,entries);fmt32(m->blocks[2]+B-28,m->free);
    return IFS_FS_OK;
}
static int copy_ranges(Medium *m,Medium *next,unsigned file,uint64_t at,
                       const uint8_t *src,unsigned bytes,unsigned dest)
{
    Regular *f=m->file+file;uint64_t size=!bytes&&!dest?at:(f->size>at+bytes?f->size:at+bytes);
    if(STRIDE==14&&size>UINT32_MAX)return IFS_FS_UNSUPPORTED;
    unsigned count=block_count(size),old=block_count(f->size);
    if(count>old&&count-old>m->free)return IFS_FS_NO_SPACE;
    unsigned run=0,offset=0,search=FMT_BITMAP+m->maps,nr=0;
    Span *replacement=m->scratch.pending;uint8_t buffer[B];
    for(unsigned i=0;i<count;i++){
        if(cancelled_update(m))return IFS_FS_BUSY;
        unsigned block=0;
        if(i<old){
            const Span *x=m->runs+f->first+run;
            block=x->key+offset;
            if(++offset==x->n){run++;offset=0;}
        }
        uint64_t a=(uint64_t)i*B,z=a+B;
        if(dest||!block||(a<at+bytes&&z>at)||(f->size>a&&f->size<z&&size>f->size)){
            if(block){
                int rc=read_block_at(m,block,buffer);if(rc)return rc;
                assign(next,block,1);
                if(z>f->size)memset(buffer+(f->size-a),0,(size_t)(z-f->size));
            }else memset(buffer,0,B);
            if(dest)block=dest+i;
            else{
                while(search<m->total-1&&!available(m,search))search++;
                if(search>=m->total-1)return IFS_FS_NO_SPACE;
                block=search++;
            }
            if(!contains_run(m,block,1)||!available(m,block))return IFS_FS_CORRUPT;
            if(bytes&&a<at+bytes&&z>at){
                uint64_t begin=a>at?a:at,end=z<at+bytes?z:at+bytes;
                memcpy(buffer+(begin-a),src+(begin-at),(size_t)(end-begin));
            }
            int rc=write_checked(m,block,buffer);if(rc)return rc;
            assign(next,block,0);
        }
        if(nr&&replacement[nr-1].key+replacement[nr-1].n==block&&
            (STRIDE!=14||replacement[nr-1].n<65535))replacement[nr-1].n++;
        else{
            if(nr==RUN_MAX)return IFS_FS_NO_SPACE;
            replacement[nr++]=(Span){block,1};
        }
    }
    for(;run<f->number;run++,offset=0){
        Span x=m->runs[f->first+run];
        for(unsigned j=offset;j<x.n;j++)assign(next,x.key+j,1);
    }
    next->free=next->free+old-count;
    return rebuild_tree(next,file,replacement,nr,size);
}
static int change_file(Sfs2Session *s,Medium *m,unsigned file,uint64_t at,
                       const void *src,unsigned bytes,unsigned dest)
{
    Medium *next=duplicate(m);if(!next)return IFS_FS_NO_MEMORY;
    int rc=copy_ranges(m,next,file,at,src,bytes,dest);
    if(rc){discard_memory(m->host,next);return rc;}
    return submit(s,m,next);
}
static int sfs_write_range(void *handle,const char *path,uint64_t at,const void *src,uint32_t n)
{
    char name[108];unsigned length;int rc=safe_name(path,name,&length);if(rc)return rc;
    if(!src&&n)return IFS_FS_INVALID;
    Sfs2Session *s;rc=pin(handle,1,0,&s);if(rc)return rc;
    const IfsFsHostRuntimeV2 *h=&s->reader.host;
    if(at>h->volume_bytes||n>h->volume_bytes-at)return unpin(s,NULL,IFS_FS_INVALID);
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(h,0,&m);
    if(rc)return unpin(s,m,rc);
    int file=lookup_regular(m,name);
    if(file<0)rc=IFS_FS_NOT_FOUND;
    else if(n)rc=change_file(s,m,(unsigned)file,at,src,n,0);
    return unpin(s,m,rc);
}

/* Keep the recycled directory and rebuild the compact hash and extent indices
 * together. No modified block is published until commit_sfs validates ownership. */
static int pack_objects(const Medium *m,Medium *next,unsigned change,const char *to,unsigned n)
{
    uint8_t *hash=next->blocks[3],*nodes=next->blocks[6],*dir=next->blocks[7];
    fmt_header(hash,block_id(3),3);fmt32(hash+12,1);
    fmt_header(nodes,block_id(6),6);fmt32(nodes+12,1);fmt32(nodes+16,1);fmt32(nodes+20,2);
    for(unsigned i=0;i<4;i++)fmt32(nodes+40+10*i,UINT32_MAX);
    index_entry(hash,nodes,2,".recycled");
    unsigned at=24+((RECORD+12)&~1u);memset(dir+at,0,B-at);
    next->files=0;
    for(unsigned i=0;i<m->files;i++){
        const Regular *f=m->file+i;
        if(i==change&&!to){
            for(unsigned r=0;r<f->number;r++){
                Span x=m->runs[f->first+r];
                for(unsigned j=0;j<x.n;j++)assign(next,x.key+j,1);
                next->free+=x.n;
            }
            continue;
        }
        const uint8_t *old=m->blocks[7]+f->pos;
        const char *name=i==change?to:(const char *)old+RECORD;
        unsigned len=i==change?n:f->name_len;
        if(at+RECORD+len+2>B)return IFS_FS_NO_SPACE;
        Regular *out=next->file+next->files;*out=*f;
        out->pos=at;out->name_len=len;out->node=7+next->files++;
        memcpy(dir+at,old,RECORD);fmt32(dir+at+4,out->node);
        memcpy(dir+at+RECORD,name,len);
        index_entry(hash,nodes,out->node,name);
        at+=(RECORD+len+3)&~1u;
    }
    return rebuild_tree(next,FILE_MAX,NULL,0,0);
}
static int edit_file(void *handle,const char *path,const char *to,uint64_t size,unsigned op)
{
    char name[108];unsigned n;int rc=safe_name(path,name,&n);if(rc)return rc;
    char destination[108];
    if(op==IFS_FS_CORE_RENAME){
        rc=safe_name(to,destination,&n);if(rc)return rc;
        to=destination;
    }
    Sfs2Session *s;rc=pin(handle,1,0,&s);if(rc)return rc;
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(&s->reader.host,0,&m);
    if(rc)return unpin(s,m,rc);
    int index=lookup_regular(m,name);
    if(index<0)return unpin(s,m,IFS_FS_NOT_FOUND);
    unsigned i=(unsigned)index;
    if(op==IFS_FS_CORE_TRUNCATE){
        if(size>s->reader.host.volume_bytes)return unpin(s,m,IFS_FS_NO_SPACE);
        rc=size==m->file[i].size?IFS_FS_OK:change_file(s,m,i,size,NULL,0,0);
        return unpin(s,m,rc);
    }
    if(to){
        int other=lookup_regular(m,to);
        if(equal_name((const uint8_t *)".recycled",to)||(other>=0&&other!=index))
            return unpin(s,m,IFS_FS_EXISTS);
    }
    Medium *next=duplicate(m);if(!next)return unpin(s,m,IFS_FS_NO_MEMORY);
    rc=pack_objects(m,next,i,to,n);
    if(rc)discard_memory(m->host,next);
    else rc=submit(s,m,next);
    return unpin(s,m,rc);
}

static int remove_regular(void *h,const char *p)
{return edit_file(h,p,NULL,0,IFS_FS_CORE_REMOVE);}
static int rename_regular(void *h,const char *p,const char *to)
{return edit_file(h,p,to,0,IFS_FS_CORE_RENAME);}
static int truncate_regular(void *h,const char *p,uint64_t bytes)
{return edit_file(h,p,NULL,bytes,IFS_FS_CORE_TRUNCATE);}
