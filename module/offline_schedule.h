/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A 16-bit SFS extent length can describe only part of a contiguous
 * large file. Verify the physical range independently of record count. */
static int contiguous_range(const Medium *m,const Regular *f,unsigned start,unsigned count)
{
    for(unsigned i=0;i<f->number;i++){
        Span r=m->runs[f->first+i];
        if(r.key!=start||r.n>count)return 0;
        count-=r.n;start+=r.n;
    }
    return count==0;
}
static int plan_item(Medium *m,unsigned file,unsigned policy,Schedule *p)
{
    const Regular *f=m->file+file;
    if(!f->number)return IFS_FS_OK;
    unsigned count=block_count(f->size),gap=policy?(count+9)/10:0;
    unsigned start=m->runs[f->first].key;
    int moving=!contiguous_range(m,f,start,count)||!all_free(m,start+count,gap);
    if(moving){
        unsigned run=0;start=0;
        for(unsigned b=FMT_BITMAP+m->maps;b<m->total-1;b++){
            if(!available(m,b))run=0;
            else if(++run==count+gap){start=b+1-run;break;}
        }
        if(!start)return IFS_FS_NO_SPACE;
        for(unsigned j=0;j<f->number;j++){
            Span r=m->runs[f->first+j];
            for(unsigned k=0;k<r.n;k++)assign(m,r.key+k,1);
        }
    }
    for(unsigned k=0;k<count+gap;k++)assign(m,start+k,0);
    p->files[p->count++]=(Placement){f->node,start,count,gap,(unsigned)moving,f->size};
    return IFS_FS_OK;
}
static int sfs_plan(void *handle,const char *path,uint32_t policy,void **out)
{
    if(!out)return IFS_FS_INVALID;
    /* Analysis computes a plan without writing. Execution requires
     * a new plan on an exclusive writer mount. */
    *out=NULL;if(!path||*path!='/'||(policy!=0&&policy!=10))return IFS_FS_INVALID;
    Sfs2Session *s;int rc=pin(handle,0,0,&s);if(rc)return rc;
    const IfsFsHostRuntimeV2 *h=&s->reader.host;
    Medium *m=NULL;rc=s->schedule?IFS_FS_BUSY:open_medium(h,0,&m);
    if(rc)return unpin(s,m,rc);
    Schedule *p=h->allocate(h->context,sizeof(*p));
    if(!p)return unpin(s,m,IFS_FS_NO_MEMORY);
    memset(p,0,sizeof(*p));
    /* Different readers may simulate placement concurrently. */
    ifs_fs_ro_sessions_lock_v2(&sessions);
    if(plan_serial!=UINTPTR_MAX)p->token=++plan_serial;
    ifs_fs_ro_sessions_unlock_v2(&sessions);
    if(!p->token){h->release(h->context,p);return unpin(s,m,IFS_FS_BUSY);}
    if(path[1]){
        Target t;rc=find_path(m,path,&t);
        if(!rc&&t.index<0)rc=IFS_FS_NOT_FOUND;
        if(!rc){
            const Regular *f=m->file+t.index;
            if(!f->hash)rc=plan_item(m,(unsigned)t.index,policy,p);
            else for(unsigned i=0;!rc&&i<m->files;i++)
                if(below(m,m->file[i].parent,f->node))rc=plan_item(m,i,policy,p);
        }
    }else for(unsigned i=0;!rc&&i<m->files;i++)rc=plan_item(m,i,policy,p);
    if(rc)discard_memory(h,p);
    else{s->schedule=p;*out=(void *)p->token;}
    return unpin(s,m,rc);
}
static int sfs_run(void *handle,void *token,uint64_t *moved)
{
    Sfs2Session *s;int rc=pin(handle,1,0,&s);if(rc)return rc;
    Schedule *p=s->schedule;
    if(!p||p->token!=(uintptr_t)token)return unpin(s,NULL,IFS_FS_INVALID);
    if(!moved&&p->done!=p->count)return unpin(s,NULL,IFS_FS_BUSY);
    Medium *m=NULL;rc=open_medium(&s->reader.host,0,&m);
    if(rc)return unpin(s,NULL,rc);
    for(unsigned i=0;i<p->count;i++){
        const Placement *x=p->files+i;
        int file=object_index(m,x->node);
        if(file<0||m->file[file].hash||m->file[file].size!=x->size){rc=IFS_FS_BUSY;break;}
        if(moved&&p->done==i){
            if(x->move){
                if(!all_free(m,x->start,x->blocks+x->gap)){rc=IFS_FS_BUSY;break;}
                rc=change_file(s,m,file,0,NULL,0,x->start);if(rc)break;
                *moved+=x->size;
            }
            p->done++;
        }
        Regular *f=m->file+file;
        if(!contiguous_range(m,f,x->start,x->blocks)||
           !all_free(m,x->start+x->blocks,x->gap)){rc=IFS_FS_CORRUPT;break;}
    }
    return unpin(s,m,rc);
}
static int sfs_execute(void *handle,void *token,uint64_t *moved)
{
    if(!moved)return IFS_FS_INVALID;
    *moved=0;return sfs_run(handle,token,moved);
}
static int sfs_verify(void *handle,void *token){return sfs_run(handle,token,NULL);}
static void sfs_release(void *handle,void *token)
{
    Sfs2Session *s;if(pin(handle,0,1,&s))return;
    Schedule *p=s->schedule;
    if(p&&p->token==(uintptr_t)token){s->schedule=NULL;discard_memory(&s->reader.host,p);}
    (void)unpin(s,NULL,IFS_FS_OK);
}
