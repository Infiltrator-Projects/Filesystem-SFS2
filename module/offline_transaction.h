/* SPDX-License-Identifier: GPL-3.0-or-later
 * Native SFS transaction storage, big-endian 68k operation records,
 * longword compression. Each update carries complete metadata blocks
 * using literal runs of 64 longwords. No process-specific redo format.
 * The log lives in blocks free in both the old and proposed bitmaps. */
enum { CHUNK=256, DATA_BYTES=B-16, LITERAL_BYTES=B+B/CHUNK, OP_BYTES=LITERAL_BYTES+8 };
static int mutable_index(unsigned i)
{return i>=1&&i!=4;}
static int write_marker(Medium *m,unsigned first)
{
    uint8_t p[B];fmt_header(p,first?TRFA:TROK,4);fmt32(p+12,first);sum_block(p);
    int rc=write_checked(m,4,p);if(!rc)rc=barrier(m);
    if(!rc)memcpy(m->blocks[4],p,B);
    return rc;
}
static int apply_blocks(Medium *m,const uint8_t *targets)
{
    for(unsigned i=1;i<FMT_BITMAP+m->maps;i++)if(targets[i]){
        int rc=write_checked(m,i,m->blocks[i]);if(rc)return rc;
    }
    int rc=barrier(m);return rc?rc:write_marker(m,0);
}
static int replay_checked(Medium *m,int apply)
{
    unsigned disk[LOG_MAX],n=0,k=longword(m->blocks[4]+12);
    uint8_t targets[FMT_BITMAP+MAX_MAPS]={0},raw[B];
    uint8_t *stream=m->host->allocate(m->host->context,LOG_MAX*DATA_BYTES);
    if(!stream)return IFS_FS_NO_MEMORY;
    int rc=IFS_FS_CORRUPT;
    if(!k)goto done;
    while(k){
        if(!contains_run(m,k,1)||n==LOG_MAX)goto done;
        for(unsigned i=0;i<n;i++)if(disk[i]==k)goto done;
        int read_rc=read_block_at(m,k,raw);
        if(read_rc){rc=read_rc;goto done;}
        if(!valid_block(raw,k,TRST))goto done;
        disk[n]=k;memcpy(stream+n*DATA_BYTES,raw+16,DATA_BYTES);
        k=longword(raw+12);n++;
    }
    unsigned at=0,limit=n*DATA_BYTES,prior=0;
    while(at+2<=limit&&word(stream+at)){
        uint8_t *s=stream+at;
        if(limit-at<OP_BYTES||word(s)!=LITERAL_BYTES||s[6]!=1||s[OP_BYTES-1])goto done;
        unsigned number=longword(s+2);
        if(number<=prior||number>=FMT_BITMAP+m->maps)goto done;
        prior=number;
        unsigned i=number;
        if(!mutable_index(i)||targets[i])goto done;
        targets[i]=1;s+=7;
        for(unsigned j=0;j<B;j+=CHUNK){
            if(*s++!=255)goto done;
            memcpy(m->blocks[i]+j,s,CHUNK);s+=CHUNK;
        }
        at+=OP_BYTES;
    }
    if(!at||limit-at>=DATA_BYTES)goto done;
    while(at<limit)if(stream[at++])goto done;
    rc=census_sfs(m);if(rc)goto done;
    for(unsigned i=0;i<n;i++)if(!available(m,disk[i])){rc=IFS_FS_CORRUPT;goto done;}
    /* Never replay a write into a spare admin slot. Only the completely
     * reconstructed graph can tell which children belong to the tree. */
    for(unsigned i=FIRST_LEAF;i<FMT_BITMAP;i++)
        if(targets[i]&&!active_metadata(m,i)){rc=IFS_FS_CORRUPT;goto done;}
    if(apply)rc=apply_blocks(m,targets);
done:
    discard_memory(m->host,stream);return rc;
}
static int commit_sfs(Medium *m,const Medium *prior)
{
    uint8_t targets[FMT_BITMAP+MAX_MAPS]={0},raw[B];unsigned ops=0;
    for(unsigned i=1;i<FMT_BITMAP+m->maps;i++)if(mutable_index(i)&&active_metadata(m,i)){
        sum_block(m->blocks[i]);
        if(memcmp(m->blocks[i],prior->blocks[i],B)){targets[i]=1;ops++;}
    }
    if(!ops)return IFS_FS_OK;
    int rc=census_sfs(m);if(rc)return rc;
    unsigned n=(ops*OP_BYTES+DATA_BYTES-1)/DATA_BYTES,disk[LOG_MAX],found=0;
    if(n>LOG_MAX)return IFS_FS_NO_SPACE;
    for(unsigned k=m->total-1;k>FMT_BITMAP+m->maps&&found<n;){
        k--;
        if(available(m,k)&&available(prior,k))disk[found++]=k;
    }
    if(found!=n)return IFS_FS_NO_SPACE;
    uint8_t *stream=m->host->allocate(m->host->context,n*DATA_BYTES);
    if(!stream)return IFS_FS_NO_MEMORY;
    memset(stream,0,n*DATA_BYTES);
    uint8_t *s=stream;
    for(unsigned i=1;i<FMT_BITMAP+m->maps;i++)if(targets[i]){
        fmt16(s,LITERAL_BYTES);fmt32(s+2,i);s[6]=1;s+=7;
        for(unsigned j=0;j<B;j+=CHUNK){*s++=255;memcpy(s,m->blocks[i]+j,CHUNK);s+=CHUNK;}
        s++;
    }
    rc=barrier(m);
    for(unsigned i=0;!rc&&i<n;i++){
        fmt_header(raw,TRST,disk[i]);fmt32(raw+12,i+1<n?disk[i+1]:0);
        memcpy(raw+16,stream+i*DATA_BYTES,DATA_BYTES);sum_block(raw);
        rc=write_checked(m,disk[i],raw);
    }
    discard_memory(m->host,stream);
    if(!rc)rc=barrier(m);
    if(!rc&&cancelled_update(m))rc=IFS_FS_BUSY;
    if(!rc)rc=write_marker(m,disk[0]);
    if(!rc)rc=apply_blocks(m,targets);
    return rc;
}
