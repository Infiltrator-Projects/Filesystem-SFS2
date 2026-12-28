/* SPDX-License-Identifier: GPL-3.0-or-later
 * Offline SmartFilesystem update profile. The same directory, hash,
 * object-node, extent and bitmap records are used by the native reader.
 * The first ADMC owns blocks 1..32. Its 25 optional slots can hold
 * native directory hashes, object containers and BNDC extent leaves.
 */
enum { B=FMT_BLOCK, DATA_BITS=(B-12)*8, RECORD=27, STRIDE=16,
       LEAF_MAX=(B-16)/STRIDE, FIRST_LEAF=8, LEAVES=FMT_BITMAP-FIRST_LEAF,
       RUN_MAX=LEAF_MAX*LEAVES, FILE_MAX=120, MAX_MAPS=129,
       LOG_MAX=MAX_MAPS+FMT_BITMAP+3, TRST=0x54525354,TROK=0x54524f4b,TRFA=0x54524641 };
typedef struct {unsigned key,n;} Span;
typedef struct {
    unsigned node,pos,name_len,first,number,parent,container,hash,child;
    uint64_t size;
} Regular;
typedef struct {
    unsigned total,maps,files,used,free,interrupted;
    uint32_t directory_bits;
    const IfsFsHostRuntimeV2 *host;
    Regular file[FILE_MAX];
    Span runs[RUN_MAX];
    /* All block indices are physical. The scratch space changes hands
     * only after the entire original extent graph has been validated. */
    union { uint8_t records[RUN_MAX][STRIDE]; Span pending[RUN_MAX]; } scratch;
    uint8_t seen[RUN_MAX];
    uint8_t blocks[][B];
} Medium;
static unsigned word(const uint8_t *p){return (unsigned)p[0]*256u+p[1];}
static uint32_t longword(const uint8_t *p){return ((uint32_t)word(p)<<16)|word(p+2);}
static uint32_t block_id(unsigned i)
{
    static const uint32_t ids[]={IFS_SFS2_ROOT_ID,0x41444d43u,0x4f424a43u,0x48544142u,
                                TROK,0x424e4443u,0x4e444320u,0x4f424a43u};
    return i<FIRST_LEAF?ids[i]:i<FMT_BITMAP?ids[5]:0x42544d50u;
}
static uint32_t admin_bit(unsigned n){return UINT32_C(1)<<(32u-n);}
static int active_metadata(const Medium *m,unsigned n)
{
    return n<FIRST_LEAF||n>=FMT_BITMAP||(longword(m->blocks[1]+28)&admin_bit(n));
}
static int valid_block(const uint8_t *p,unsigned i,uint32_t id)
{return longword(p)==id&&longword(p+8)==i&&longword(p+4)==ifs_sfs2_calculate_block_checksum(p,B);}
static void sum_block(uint8_t *p){fmt32(p+4,ifs_sfs2_calculate_block_checksum(p,B));}
static int cancelled_update(const Medium *m)
{return m->host->cancelled&&m->host->cancelled(m->host->context);}
static void discard_memory(const IfsFsHostRuntimeV2 *h,void *p)
{if(p)h->release(h->context,p);}
static int read_block_at(const Medium *m,unsigned number,uint8_t *block)
{
    if(number>=m->total)return IFS_FS_CORRUPT;
    return ifs_fs_host_read_bytes_v2(m->host,(uint64_t)number*B,block,B);
}
static int write_checked(const Medium *m,unsigned number,const uint8_t *data)
{
    if(!number||number>=m->total-1)return IFS_FS_CORRUPT;
    int rc=ifs_fs_host_write_bytes_v2(m->host,(uint64_t)number*B,data,B);
    uint8_t verify[B];
    if(!rc)rc=read_block_at(m,number,verify);
    if(!rc&&memcmp(data,verify,B))rc=IFS_FS_IO_ERROR;
    return rc;
}
static int barrier(const Medium *m)
{return m->host->flush(m->host->context)?IFS_FS_IO_ERROR:IFS_FS_OK;}
static int available(const Medium *m,unsigned n)
{return (m->blocks[FMT_BITMAP+n/DATA_BITS][12+(n%DATA_BITS)/8]&(128u>>(n%8)))!=0;}
static void assign(Medium *m,unsigned n,int available_now)
{
    uint8_t *p=m->blocks[FMT_BITMAP+n/DATA_BITS]+12+(n%DATA_BITS)/8,mask=(uint8_t)(128u>>(n%8));
    if(available_now)*p|=mask;else *p&=(uint8_t)~mask;
}
static int contains_run(const Medium *m,unsigned start,unsigned n)
{
    return start>=FMT_BITMAP+m->maps&&start<m->total-1&&n&&n<=m->total-1-start;
}
static int all_free(const Medium *m,unsigned start,unsigned n)
{
    if(!n)return 1;
    if(!contains_run(m,start,n))return 0;
    for(unsigned j=0;j<n;j++)if(!available(m,start+j))return 0;
    return 1;
}
static unsigned equal_name(const uint8_t *a,const char *b)
{
    while(*a&&*b){
        unsigned x=*a++,y=(uint8_t)*b++;
        if(ifs_sfs2_fold_character((uint8_t)x)!=ifs_sfs2_fold_character((uint8_t)y))return 0;
    }
    return !*a&&!*b;
}
static int object_index(const Medium *m,unsigned node)
{
    for(unsigned i=0;i<m->files;i++)if(m->file[i].node==node)return (int)i;
    return -1;
}
static int lookup_child(const Medium *m,unsigned parent,const char *name)
{
    for(unsigned i=0;i<m->files;i++){
        const Regular *f=m->file+i;
        if(f->parent==parent&&equal_name(m->blocks[f->container]+f->pos+RECORD,name))return (int)i;
    }
    return -1;
}
static unsigned block_count(uint64_t size){return (unsigned)((size+B-1)/B);}
static unsigned span_length(const uint8_t *entry)
{return longword(entry+12);}
static uint64_t regular_size(const uint8_t *obj)
{return ifs_sfs2_decode_file_size(longword(obj+16),word(obj+20));}
/* The first branch has a zero lower bound. Further branches start at
 * their first key. Accept non-consecutive children, but never accept
 * the same admin block twice or consume an unaccounted admin slot. */
static int collect_extents(Medium *m,unsigned *keys,uint32_t *claimed_bits)
{
    const uint8_t *root=m->blocks[5];
    const uint32_t used=longword(m->blocks[1]+28);
    uint32_t owned=UINT32_C(0xfe000000);
    *keys=0;
    if(root[14]==1){
        unsigned n=word(root+12);
        if(root[15]!=STRIDE||n>LEAF_MAX)return IFS_FS_CORRUPT;
        memcpy(m->scratch.records,root+16,n*STRIDE);
        *keys=n;
    }else{
        unsigned count=word(root+12);
        if(root[14]||root[15]!=8||!count)return IFS_FS_CORRUPT;
        if(count>LEAVES)return IFS_FS_UNSUPPORTED;
        for(unsigned i=0;i<count;i++){
            const uint8_t *pair=root+16+i*8;
            unsigned child=longword(pair+4);
            if(child<FIRST_LEAF||child>=FMT_BITMAP)return IFS_FS_UNSUPPORTED;
            uint32_t bit=admin_bit(child);
            if((owned&bit)||!(used&bit))return IFS_FS_CORRUPT;
            owned|=bit;
            const uint8_t *leaf=m->blocks[child];
            if(!valid_block(leaf,child,block_id(5)))return IFS_FS_CORRUPT;
            if(!leaf[14])return IFS_FS_UNSUPPORTED;
            unsigned n=word(leaf+12);
            if(leaf[14]!=1||leaf[15]!=STRIDE||!n||n>LEAF_MAX||
               longword(pair)!=(i?longword(leaf+16):0u))return IFS_FS_CORRUPT;
            memcpy(m->scratch.records+*keys,leaf+16,n*STRIDE);
            *keys+=n;
        }
    }
    *claimed_bits=owned;
    return IFS_FS_OK;
}
static int check_chain(Medium *m,Regular *f,unsigned keys)
{
    uint32_t k=longword(m->blocks[f->container]+f->pos+12),prev=f->node|UINT32_C(0x80000000);
    unsigned left=block_count(f->size);
    f->first=m->used;f->number=0;
    while(k){
        unsigned j=0,hi=keys;
        while(j<hi){
            unsigned mid=j+(hi-j)/2;
            if(longword(m->scratch.records[mid])<k)j=mid+1;
            else hi=mid;
        }
        if(j==keys||m->seen[j])return IFS_FS_CORRUPT;
        const uint8_t *item=m->scratch.records[j];
        if(longword(item)!=k)return IFS_FS_CORRUPT;
        m->seen[j]=1;
        unsigned blocks=span_length(item);
        if(!blocks||blocks>left||longword(item+8)!=prev)return IFS_FS_CORRUPT;
        m->runs[m->used++]=(Span){k,blocks};f->number++;
        prev=k;k=longword(item+4);left-=blocks;
    }
    return left?IFS_FS_CORRUPT:IFS_FS_OK;
}
static int index_entry(uint8_t *hash,uint8_t *nodes,unsigned id,unsigned container,const char *name)
{
    unsigned code=fmt_hash(name);
    uint8_t *head=hash+16+4*(code%((B-16)/4)),*slot=nodes+20+10*(id-1);
    fmt32(slot,container);fmt32(slot+4,longword(head));fmt16(slot+8,code);fmt32(head,id);
    return IFS_FS_OK;
}
/* A directory hash, object container or extent leaf must have exactly
 * one owner in the first administration region. Validate indices before
 * reading blocks or computing the corresponding bit. */
static int claim_directory(Medium *m,unsigned block,unsigned owner,unsigned kind,uint32_t *bits)
{
    if(block<FIRST_LEAF||block>=FMT_BITMAP)return IFS_FS_CORRUPT;
    uint32_t bit=admin_bit(block);
    const uint8_t *data=m->blocks[block];
    if((*bits&bit)||!active_metadata(m,block)||!valid_block(data,block,block_id(kind))||
       longword(data+12)!=owner)return IFS_FS_CORRUPT;
    *bits|=bit;m->directory_bits|=bit;
    return IFS_FS_OK;
}
static int census_sfs(Medium *m)
{
    for(unsigned i=0;i<m->maps+FMT_BITMAP;i++){
        if(i==4||(i>=FIRST_LEAF&&i<FMT_BITMAP))continue;
        if(!valid_block(m->blocks[i],i,block_id(i)))return IFS_FS_CORRUPT;
    }
    const uint8_t *root=m->blocks[2],*admin=m->blocks[1],*d=m->blocks[7];
    if(longword(admin+12)||longword(admin+16)||admin[20]!=32||longword(admin+24)!=1||
       admin[21]||admin[22]||admin[23]||longword(root+12)||longword(root+16)||longword(root+20)||
       longword(root+28)!=1||longword(root+36)!=3||longword(root+40)!=7||root[24+RECORD-1]!=128||
       longword(d+12)!=1||longword(d+20)||longword(d+28)!=2||
       longword(d+36)||longword(d+40)||d[24+RECORD-1]!=135||
       memcmp(d+24+RECORD,".recycled",sizeof(".recycled"))||d[24+RECORD+10])return IFS_FS_UNSUPPORTED;
    /* Additional administration regions need their own ownership walk. */
    for(unsigned i=32;i<B;i++)if(admin[i])return IFS_FS_UNSUPPORTED;
    unsigned keys=0,end=FMT_BITMAP+m->maps,claimed=0;
    uint32_t bits=0;
    int tree_rc=collect_extents(m,&keys,&bits);
    if(tree_rc)return tree_rc;
    memset(m->seen,0,keys);
    for(unsigned j=0;j<keys;j++){
        const uint8_t *x=m->scratch.records[j];unsigned k=longword(x),n=span_length(x);
        if(k<end||!contains_run(m,k,n))return IFS_FS_CORRUPT;
        for(unsigned q=0;q<n;q++)if(available(m,k+q))return IFS_FS_CORRUPT;
        end=k+n;claimed+=n;
    }
    unsigned free_count=0;
    for(unsigned group=0;group<m->maps;group++){
        const uint8_t *map=m->blocks[FMT_BITMAP+group];
        for(unsigned j=12;j<B;j++){
            unsigned value=map[j];
            for(;value;value&=value-1)free_count++;
        }
    }
    for(unsigned i=0;i<FMT_BITMAP+m->maps;i++)if(available(m,i))return IFS_FS_CORRUPT;
    for(unsigned i=m->total-1;i<m->maps*DATA_BITS;i++)if(available(m,i))return IFS_FS_CORRUPT;
    if(free_count+claimed!=m->total-1-FMT_BITMAP-m->maps||
       longword(root+B-28)!=free_count)return IFS_FS_CORRUPT;
    m->free=free_count;m->files=m->used=0;
    uint8_t hash[B],nodes[B];
    fmt_header(nodes,block_id(6),6);fmt32(nodes+12,1);fmt32(nodes+16,1);fmt32(nodes+20,2);
    for(unsigned i=0;i<4;i++)fmt32(nodes+40+10*i,UINT32_MAX);
    m->directory_bits=0;
    /* Appending discovered children to the same bounded list keeps
     * enumeration iterative and rejects cycles and duplicate identities. */
    for(unsigned pass=0;pass<=m->files;pass++){
        unsigned parent=1,ht=3,container=7,at=24;
        if(pass){
            const Regular *dir=m->file+pass-1;
            if(!dir->hash)continue;
            parent=dir->node;ht=dir->hash;container=dir->child;
            int rc=claim_directory(m,ht,parent,3,&bits);if(rc)return rc;
        }
        fmt_header(hash,block_id(3),ht);fmt32(hash+12,parent);
        if(!pass){
            index_entry(hash,nodes,2,7,".recycled");
            at+=((RECORD+12)&~1u);
        }
        /* Block 7 is the permanent head of the root directory. Every
         * other OBJC must claim a distinct allocated administration slot
         * before access. Reuse, cycles and links back to 7 fail here. */
        unsigned previous=0;
        while(container){
            if(pass||previous){
                int rc=claim_directory(m,container,parent,7,&bits);if(rc)return rc;
            }
            const uint8_t *data=m->blocks[container];
            if(longword(data+20)!=previous)return IFS_FS_CORRUPT;
            while(at+RECORD+2<=B&&longword(data+at+4)){
                const uint8_t *obj=data+at,*name=obj+RECORD;
                unsigned node=longword(obj+4),kind=obj[RECORD-1],n=0;
                if(m->files==FILE_MAX||(kind&&kind!=128)||longword(obj)||
                   longword(obj+8)!=15||node<7||node>=7+FILE_MAX)return IFS_FS_UNSUPPORTED;
                if(object_index(m,node)>=0)return IFS_FS_CORRUPT;
                while(at+RECORD+n<B&&name[n]){
                    if(n>=107||name[n]<32||(name[n]>126&&name[n]<160)||
                       name[n]==':'||name[n]=='/')return IFS_FS_UNSUPPORTED;
                    n++;
                }
                if(!n||at+RECORD+n+2>B||name[n+1]||(!pass&&equal_name(name,".recycled"))||
                   equal_name(name,".")||equal_name(name,"..")||
                   lookup_child(m,parent,(const char *)name)>=0)return IFS_FS_CORRUPT;
                Regular *f=m->file+m->files;
                *f=(Regular){.node=node,.pos=at,.name_len=n,.parent=parent,.container=container};
                if(kind){
                    f->hash=longword(obj+12);f->child=longword(obj+16);
                    if(!f->hash||word(obj+20))return IFS_FS_UNSUPPORTED;
                }else{
                    f->size=regular_size(obj);
                    if(f->size>(uint64_t)m->total*B)return IFS_FS_CORRUPT;
                    int rc=check_chain(m,f,keys);if(rc)return rc;
                }
                index_entry(hash,nodes,node,container,(const char *)name);
                m->files++;at+=(RECORD+n+3)&~1u;
            }
            for(unsigned i=at;i<B;i++)if(data[i])return IFS_FS_UNSUPPORTED;
            previous=container;container=longword(data+16);at=24;
        }
        if(memcmp(hash+12,m->blocks[ht]+12,B-12))return IFS_FS_CORRUPT;
    }
    if(bits!=longword(admin+28))return IFS_FS_UNSUPPORTED;
    if(m->used!=keys||memcmp(nodes+12,m->blocks[6]+12,B-12))return IFS_FS_CORRUPT;
    return IFS_FS_OK;
}
static int replay_checked(Medium *m,int apply);
static int open_medium(const IfsFsHostRuntimeV2 *h,int action,Medium **out)
{
    *out=NULL;
    if(h->volume_bytes%B||h->volume_bytes<(UINT64_C(16)<<20)||
       h->volume_bytes>(UINT64_C(16)<<30)||h->logical_sector_bytes>B)return IFS_FS_ACCESS;
    unsigned total=(unsigned)(h->volume_bytes/B),maps=(total+DATA_BITS-1)/DATA_BITS;
    if(maps>MAX_MAPS)return IFS_FS_UNSUPPORTED;
    Medium *m=h->allocate(h->context,sizeof(*m)+(FMT_BITMAP+maps)*B);
    if(!m)return IFS_FS_NO_MEMORY;
    m->host=h;m->maps=maps;m->total=total;m->interrupted=0;
    int rc=IFS_FS_OK;
    for(unsigned i=0;i<FMT_BITMAP+maps&&!rc;i++)rc=read_block_at(m,i,m->blocks[i]);
    uint8_t backup[B],*r=m->blocks[0];
    if(!rc)rc=read_block_at(m,total-1,backup);
    if(!rc&&(!valid_block(r,0,IFS_SFS2_ROOT_ID)||!valid_block(backup,total-1,IFS_SFS2_ROOT_ID)||
       memcmp(r+12,backup+12,B-12)||word(r+12)!=IFS_SFS2_STRUCTURE_VERSION||r[20]!=64||
       longword(r+48)!=total||longword(r+52)!=B||longword(r+96)!=FMT_BITMAP||
       longword(r+100)!=1||longword(r+104)!=2||longword(r+108)!=5||longword(r+112)!=6))
        rc=IFS_FS_UNSUPPORTED;
    if(!rc&&valid_block(m->blocks[4],4,TRFA)){
        m->interrupted=1;
        if(action==0)rc=IFS_FS_BUSY;
        else rc=replay_checked(m,action==2);
    }else if(!rc&&!valid_block(m->blocks[4],4,TROK))rc=IFS_FS_CORRUPT;
    else if(!rc)rc=census_sfs(m);
    if(rc)discard_memory(h,m);else *out=m;
    return rc;
}
