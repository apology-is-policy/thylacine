#include <thylacine/loom_service_wire.h>
#include <thylacine/errno.h>

// Exactly one session_send call under the actual client's lock. kind is an
// internal program step: GETATTR precedes ordinary search/open DAC checks;
// selecting WALK/LOPEN here does NOT establish that authority. Caller retains
// exact FID claims, payload, creator image and absolute request deadline.
static int loom_private_wire_build(struct p9_session *s,u8 *out,size_t cap,void *ctx) {
    struct loom_service_wire *w=ctx;
    if(!s || !out || !w || w->built || w->fid==P9_NOFID)return -T_E_INVAL;
    u32 msize=s->negotiated_msize?s->negotiated_msize:s->msize;
    if(cap>msize)cap=msize;
    u32 count=w->count;
    if(w->kind==P9_TREAD || w->kind==P9_TWRITE) {
        if(count>w->payload_capacity || (count && !w->payload))return -T_E_INVAL;
        // Match ordinary client limits: Rread header+count is 11 bytes;
        // Twrite header+fid+offset+count is 23. Output capacity also bounds write.
        u32 bound=w->kind==P9_TWRITE?(u32)cap:msize;
        u32 overhead=w->kind==P9_TWRITE?P9_HDR_LEN+16u:P9_HDR_LEN+4u;
        u32 limit=bound>overhead?bound-overhead:0;
        if(count && !limit)return -T_E_INVAL;
        if(w->iounit && w->iounit<limit)limit=w->iounit;
        if(limit>INT32_MAX)limit=INT32_MAX;
        if(count>limit)count=limit;
        if(w->offset>UINT64_MAX-count)return -T_E_INVAL;
    }
    int rc;
    u32 new_fid=w->fid;
    u64 attr_mask=0;
    u16 names=0;
    switch(w->kind) {
    case P9_TGETATTR:
        attr_mask=P9_GETATTR_MODE|P9_GETATTR_UID|P9_GETATTR_GID;
        rc=p9_session_send_getattr(s,out,cap,w->fid,attr_mask);break;
    case P9_TWALK: {
        u16 n=w->component_len;
        if(n>255 || (n==1 && w->component[0]=='.') ||
           (n==2 && w->component[0]=='.' && w->component[1]=='.'))return -T_E_INVAL;
        for(u16 i=0;i<n;++i)if(!w->component[i] || w->component[i]=='/')return -T_E_INVAL;
        const u8 *name=w->component;size_t len=n;names=n?1:0;
        // An async walk cannot wait for a fid slot here (ARCH 21.12): READY
        // holds a queued walk back while one is owed, so IO reads the reply.
        // The number is the walk's slot, taken by this build (part 4).
        // Its Proc's share first, before the table is read (part 5).
        bool share=!w->exempt;
        if(w->payer && fid_payer_at_share(w->payer,share))return -P9_E_MFILE;
        switch(p9_session_fid_room(s,w->exempt)) {
        case P9_SLOT_OWED:case P9_SLOT_STAGED:return -P9_E_AGAIN;
        case P9_SLOT_FULL:return -P9_E_NFILE;
        case P9_SLOT_NOMEM:return -P9_E_NOMEM;
        case P9_SLOT_FREE:case P9_SLOT_GROW:break;
        }
        if(w->payer && fid_payer_charge(w->payer,share))return -P9_E_MFILE;
        rc=p9_session_send_walk(s,out,cap,w->fid,w->exempt,&new_fid,names,&name,&len);
        if(w->payer && (rc<=0 || p9_session_charge_slot(s,new_fid,w->payer,share)))
            fid_payer_uncharge(w->payer,share);
        if(rc>0)w->new_fid=new_fid;
        break;
    }
    case P9_TLOPEN:
        if(w->mode>2)return -T_E_INVAL;
        rc=p9_session_send_lopen(s,out,cap,w->fid,w->mode);break;
    case P9_TREAD:
        rc=p9_session_send_read(s,out,cap,w->fid,w->offset,count);break;
    case P9_TWRITE:
        rc=p9_session_send_write(s,out,cap,w->fid,w->offset,count,w->payload);break;
    case P9_TCLUNK:
        rc=p9_session_send_clunk(s,out,cap,w->fid,w->exempt);break;
    default:return -T_E_OPNOTSUPP;
    }
    if(rc<=0)return rc;
    // Session outstanding uses new_fid==fid for every non-WALK request.
    // Publish expectations only after the matching real builder succeeded.
    w->expect.fid=w->fid;w->expect.new_fid=new_fid;w->expect.kind=w->kind;
    w->expect.count=count;w->expect.attr_mask=attr_mask;w->expect.walk_names=names;
    w->built=true;
    return rc;
}
int loom_private_wire_submit(struct p9_client *c,struct p9_rpc *rpc,struct loom_service_wire *w) {
    if(!w)return -T_E_INVAL;
    w->built=false;w->local_again=false;
    int rc=p9_client_submit_async(c,rpc,loom_private_wire_build,w);
    // This is the submit return, not callback status. Accepted submissions
    // return zero even when a later server reply reports EAGAIN.
    w->local_again=(rc==-P9_E_AGAIN);
    return rc;
}
bool loom_private_wire_retry(const struct loom_service_wire *w,int error,
                             const struct loom_service_reply *reply) {
    return w && reply && w->local_again && !error && reply->result==-T_E_AGAIN;
}
