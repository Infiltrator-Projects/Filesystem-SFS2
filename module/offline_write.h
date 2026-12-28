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
typedef struct {unsigned parent;int index;char name[108];} Target;
static int find_path(const Medium *m,const char *path,Target *out)
{
    if(!path||*path!='/')return IFS_FS_INVALID;
    unsigned parent=1;
    const char *p=path+1;
    for(unsigned depth=0;depth<=FILE_MAX;depth++){
        char raw[215];unsigned count=0,n=0;
        while(*p&&*p!='/'){
            if(count>=sizeof(raw)-1)return IFS_FS_UNSUPPORTED;
            raw[count++]=*p++;
        }
        raw[count]=0;
        int rc=native_component(raw,out->name,107,&n);if(rc)return rc;
        if((n==1&&raw[0]=='.')||(n==2&&raw[0]=='.'&&raw[1]=='.'))return IFS_FS_INVALID;
        int i=lookup_child(m,parent,out->name);
        if(!*p){out->parent=parent;out->index=i;return IFS_FS_OK;}
        if(i<0||!m->file[i].hash)return IFS_FS_NOT_FOUND;
        parent=m->file[i].node;p++;
    }
    return IFS_FS_INVALID;
}
static int protected_name(const Target *t)
{return t->parent==1&&equal_name((const uint8_t *)".recycled",t->name);}
static int below(const Medium *m,unsigned parent,unsigned ancestor)
{
    for(unsigned i=0;i<FILE_MAX&&parent!=1;i++){
        if(parent==ancestor)return 1;
        int slot=object_index(m,parent);
        if(slot<0)return 0;
        parent=m->file[slot].parent;
    }
    return 0;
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
static int pack_tree(Medium *m,unsigned entries)
{
    uint8_t (*records)[STRIDE]=m->scratch.records;
    for(unsigned i=entries/2;i;i--)sift_extent(records,i-1,entries);
    for(unsigned i=entries;i>1;i--){
        exchange_extent(records[0],records[i-1]);sift_extent(records,0,i-1);
    }
    uint8_t *root=m->blocks[5];
    fmt_header(root,block_id(5),5);
    uint32_t bits=UINT32_C(0xfe000000)|m->directory_bits;
    if(entries<=LEAF_MAX){
        fmt16(root+12,entries);root[14]=1;root[15]=STRIDE;
        memcpy(root+16,records,entries*STRIDE);
    }else{
        unsigned count=(entries+LEAF_MAX-1)/LEAF_MAX;
        fmt16(root+12,count);root[15]=8;
        /* Distribute the remainder across the first leaves to avoid a
         * sparsely populated final node after crossing a split boundary. */
        unsigned at=0,slot=FIRST_LEAF;
        for(unsigned i=0;i<count;i++){
            while(slot<FMT_BITMAP&&(bits&admin_bit(slot)))slot++;
            if(slot>=FMT_BITMAP)return IFS_FS_NO_SPACE;
            unsigned own=slot++,n=entries/count+(i<entries%count);
            uint8_t *leaf=m->blocks[own];
            fmt_header(leaf,block_id(5),own);
            fmt16(leaf+12,n);leaf[14]=1;leaf[15]=STRIDE;
            memcpy(leaf+16,records+at,n*STRIDE);
            fmt32(root+16+8*i,i?longword(leaf+16):0u);
            fmt32(root+20+8*i,own);
            bits|=admin_bit(own);at+=n;
        }
    }
    fmt32(m->blocks[1]+28,bits);return IFS_FS_OK;
}
static int rebuild_tree(Medium *m,unsigned change,const Span *replacement,unsigned nr,uint64_t size)
{
    unsigned entries=0;
    for(unsigned i=0;i<m->files;i++){
        const Regular *f=m->file+i;
        if(f->hash)continue;
        const Span *spans=i==change?replacement:m->runs+f->first;
        unsigned count=i==change?nr:f->number;
        if(count>RUN_MAX-entries)return IFS_FS_NO_SPACE;
        uint8_t *obj=m->blocks[f->container]+f->pos;fmt32(obj+12,count?spans[0].key:0);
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
    int rc=pack_tree(m,entries);if(rc)return rc;
    fmt32(m->blocks[2]+B-28,m->free);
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
    int rc;
    if(!src&&n)return IFS_FS_INVALID;
    Sfs2Session *s;rc=pin(handle,1,0,&s);if(rc)return rc;
    const IfsFsHostRuntimeV2 *h=&s->reader.host;
    if(at>h->volume_bytes||n>h->volume_bytes-at)return unpin(s,NULL,IFS_FS_INVALID);
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(h,0,&m);
    if(rc)return unpin(s,m,rc);
    Target t;rc=find_path(m,path,&t);
    if(!rc){
        if(t.index<0)rc=IFS_FS_NOT_FOUND;
        else if(m->file[t.index].hash)rc=IFS_FS_INVALID;
        else if(n)rc=change_file(s,m,(unsigned)t.index,at,src,n,0);
    }
    return unpin(s,m,rc);
}

/* Rebuild the native hashes and object containers from a validated
 * namespace. Directory metadata grows downwards while extent leaves
 * grow upwards. A directory owns a hash even when its first block is 0. */
static int directory_block(Medium *m,unsigned *top,unsigned owner,unsigned kind,unsigned *out)
{
    if(*top<=FIRST_LEAF)return IFS_FS_NO_SPACE;
    unsigned block=--*top;
    m->directory_bits|=admin_bit(block);
    fmt_header(m->blocks[block],block_id(kind),block);
    fmt32(m->blocks[block]+12,owner);
    *out=block;return IFS_FS_OK;
}
static int pack_objects(const Medium *m,Medium *next,unsigned changed,const Target *to)
{
    unsigned end[FMT_BITMAP]={0},tail[FMT_BITMAP]={0},top=FMT_BITMAP;
    uint8_t *hash=next->blocks[3],*nodes=next->blocks[6];
    fmt_header(hash,block_id(3),3);fmt32(hash+12,1);
    fmt_header(nodes,block_id(6),6);fmt32(nodes+12,1);fmt32(nodes+16,1);fmt32(nodes+20,2);
    for(unsigned i=0;i<4;i++)fmt32(nodes+40+10*i,UINT32_MAX);
    index_entry(hash,nodes,2,7,".recycled");
    /* Keep .recycled at the head, dropping any previous overflow chain.
     * The transaction publishes all links, object locations and hash heads
     * together after the allocation and extent census has succeeded. */
    fmt32(next->blocks[7]+16,0);tail[7]=7;
    end[7]=24+((RECORD+12)&~1u);memset(next->blocks[7]+end[7],0,B-end[7]);
    next->directory_bits=0;
    for(unsigned i=0;i<next->files;i++){
        Regular *dir=next->file+i;
        if(!dir->hash)continue;
        int rc=directory_block(next,&top,dir->node,3,&dir->hash);
        if(rc)return rc;
        dir->child=0;
        for(unsigned j=0;j<next->files;j++)if(next->file[j].parent==dir->node){
            rc=directory_block(next,&top,dir->node,7,&dir->child);
            if(rc)return rc;
            tail[dir->child]=dir->child;end[dir->child]=24;break;
        }
    }
    for(unsigned i=0;i<next->files;i++){
        Regular *f=next->file+i;
        unsigned ht=3,container=7;
        if(f->parent!=1){
            int k=object_index(next,f->parent);
            if(k<0||!next->file[k].child)return IFS_FS_CORRUPT;
            ht=next->file[k].hash;container=next->file[k].child;
        }
        int prev=object_index(m,f->node);
        const uint8_t *old=NULL;
        if(prev>=0)old=m->blocks[m->file[prev].container]+m->file[prev].pos;
        const char *name;
        if(to&&changed==f->node)name=to->name;
        else if(old)name=(const char *)old+RECORD;
        else return IFS_FS_CORRUPT;
        const unsigned head=container;
        container=tail[head];
        unsigned at=end[container],n=(unsigned)strlen(name);
        if(at+RECORD+n+2>B){
            unsigned extra;
            int rc=directory_block(next,&top,f->parent,7,&extra);
            if(rc)return rc;
            fmt32(next->blocks[container]+16,extra);
            fmt32(next->blocks[extra]+20,container);
            container=tail[head]=extra;
            at=end[container]=24;
        }
        uint8_t *obj=next->blocks[container]+at;
        if(old){
            memcpy(obj,old,RECORD);memcpy(obj+RECORD,name,n+1);
            if(f->hash){fmt32(obj+12,f->hash);fmt32(obj+16,f->child);}
        }else fmt_object(obj,f->node,15,f->hash,f->child,longword(m->blocks[2]+B-24),
                         f->hash?128:0,name);
        f->pos=at;f->container=container;f->name_len=n;
        index_entry(next->blocks[ht],nodes,f->node,container,name);
        end[container]+=(RECORD+n+3)&~1u;
    }
    return rebuild_tree(next,FILE_MAX,NULL,0,0);
}
static int sfs_new(void *handle,const char *path,uint32_t type)
{
    if(type!=IFS_FS_ENTRY_FILE&&type!=IFS_FS_ENTRY_DIRECTORY)return IFS_FS_UNSUPPORTED;
    Sfs2Session *s;int rc=pin(handle,1,0,&s);if(rc)return rc;
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(&s->reader.host,0,&m);
    if(rc)return unpin(s,m,rc);
    Target t;rc=find_path(m,path,&t);if(rc)return unpin(s,m,rc);
    if(t.index>=0||protected_name(&t))return unpin(s,m,IFS_FS_EXISTS);
    if(m->files==FILE_MAX)return unpin(s,m,IFS_FS_NO_SPACE);
    unsigned node=7;
    while(node<7+FILE_MAX&&object_index(m,node)>=0)node++;
    if(node>=7+FILE_MAX)return unpin(s,m,IFS_FS_NO_SPACE);
    Medium *next=duplicate(m);if(!next)return unpin(s,m,IFS_FS_NO_MEMORY);
    next->file[next->files++]=(Regular){.node=node,.parent=t.parent,.hash=type==IFS_FS_ENTRY_DIRECTORY};
    rc=pack_objects(m,next,node,&t);
    if(rc)discard_memory(m->host,next);
    else rc=submit(s,m,next);
    return unpin(s,m,rc);
}
static int edit_file(void *handle,const char *path,const char *to,uint64_t size,unsigned op)
{
    Sfs2Session *s;int rc=pin(handle,1,0,&s);if(rc)return rc;
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(&s->reader.host,0,&m);
    if(rc)return unpin(s,m,rc);
    Target src,dst;
    rc=find_path(m,path,&src);if(rc)return unpin(s,m,rc);
    if(src.index<0)return unpin(s,m,IFS_FS_NOT_FOUND);
    unsigned i=(unsigned)src.index;
    const Regular *f=m->file+i;
    if(op==IFS_FS_CORE_TRUNCATE){
        if(f->hash)return unpin(s,m,IFS_FS_INVALID);
        if(size>s->reader.host.volume_bytes)return unpin(s,m,IFS_FS_NO_SPACE);
        rc=size==f->size?IFS_FS_OK:change_file(s,m,i,size,NULL,0,0);
        return unpin(s,m,rc);
    }
    if(op==IFS_FS_CORE_RENAME){
        rc=find_path(m,to,&dst);if(rc)return unpin(s,m,rc);
        if(protected_name(&dst)||(dst.index>=0&&dst.index!=src.index))
            return unpin(s,m,IFS_FS_EXISTS);
        if(f->hash&&below(m,dst.parent,f->node))return unpin(s,m,IFS_FS_INVALID);
    }else if(f->hash){
        for(unsigned j=0;j<m->files;j++)if(m->file[j].parent==f->node)
            return unpin(s,m,IFS_FS_BUSY);
    }
    Medium *next=duplicate(m);if(!next)return unpin(s,m,IFS_FS_NO_MEMORY);
    if(op==IFS_FS_CORE_RENAME){
        next->file[i].parent=dst.parent;
        rc=pack_objects(m,next,f->node,&dst);
    }else{
        for(unsigned j=0;j<f->number;j++){
            Span x=m->runs[f->first+j];
            for(unsigned k=0;k<x.n;k++)assign(next,x.key+k,1);
            next->free+=x.n;
        }
        next->files--;
        for(unsigned j=i;j<next->files;j++)next->file[j]=next->file[j+1];
        rc=pack_objects(m,next,f->node,NULL);
    }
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
