#include "interp.h"
#include <math.h>
#include <ctype.h>

/* Minimal tree-walk interpreter for --run.
 * Evaluates using AST node fields and (when available) src_expr.
 * Falls back to "unsupported" (rc=127) for cases it cannot safely evaluate;
 * main.c may then use the compile-and-run path. */

typedef enum { V_NULL=0,V_INT,V_FLOAT,V_NUM,V_BOOL,V_STR,V_ARR,V_OBJ,V_FUNC } VTag;
typedef struct Val Val;
typedef struct Arr Arr;
typedef struct Obj Obj;
typedef struct Func Func;

struct Arr { Val *v; int n, cap, ref; int ndim; int dims[8]; };
struct Obj { char **k; Val *v; int n, cap, ref; };
struct Func { ASTNode *fn; };
struct Val { VTag tag; long long i; double f; int numf; char *s; Arr *a; Obj *o; Func fn; };

typedef struct { char *name; Val v; int is_const; int is_locked; int cap_box; } Bind;
typedef struct Env { Bind *b; int n, cap; struct Env *parent; } Env;

typedef enum { FL_NONE=0, FL_RET, FL_BREAK, FL_CONT, FL_EXIT, FL_ERR, FL_UNSUP } Flow;
typedef struct { Program *prog; const char *src; const char *path; Flow flow; Val ret; int exit_code; char err[256]; char err_type[128]; char err_msg[256]; char err_func[128]; char err_trace[1024]; const char *cur_func; int cur_line; int cur_col; char trace_names[32][128]; int trace_lines[32]; int trace_cols[32]; int trace_depth; Val err_obj; int try_depth; } R;

static char *Sdup(const char*s){ return ltng_strdup(s?s:""); }
static int exc_is_subtype(const char *thrown, const char *catcht){
    if(!thrown || !catcht || !catcht[0]) return 1;
    if(strcmp(thrown, catcht)==0) return 1;
    if(strcmp(catcht,"*")==0 || strcmp(catcht,"Error")==0) return 1;
    for(int depth=0; depth<32 && thrown && thrown[0]; depth++){
        if(strcmp(thrown, catcht)==0) return 1;
        ExcTypeDef *td = ltng_exc_type_lookup(thrown);
        if(!td || !td->parent || !td->parent[0]) break;
        thrown = td->parent;
    }
    return 0;
}
static Val Vnull(void){ Val v; memset(&v,0,sizeof(v)); v.tag=V_NULL; v.s=Sdup("null"); return v; }
static Val Vint(long long x){ Val v; memset(&v,0,sizeof(v)); v.tag=V_INT; v.i=x; v.s=Sdup(""); return v; }
static Val Vfloat(double x){ Val v; memset(&v,0,sizeof(v)); v.tag=V_FLOAT; v.f=x; v.s=Sdup(""); return v; }
static Val Vbool(int x){ Val v; memset(&v,0,sizeof(v)); v.tag=V_BOOL; v.i=x?1:0; v.s=Sdup(""); return v; }
static Val Vbool_cmp(int x){ Val v; memset(&v,0,sizeof(v)); v.tag=V_BOOL; v.i=x?1:0; v.numf=1; v.s=Sdup(""); return v; }
static Val Vstr(const char*s){ Val v; memset(&v,0,sizeof(v)); v.tag=V_STR; v.s=Sdup(s?s:""); return v; }
static Val Varr(void){ Val v; memset(&v,0,sizeof(v)); v.tag=V_ARR; v.s=Sdup(""); v.a=(Arr*)calloc(1,sizeof(Arr)); if(v.a) v.a->ref=1; return v; }

static void vfree(Val *v){ if(!v) return; if(v->s) free(v->s); /* shallow arr/obj */ memset(v,0,sizeof(*v)); v->tag=V_NULL; v->s=Sdup(""); }
static Val Vobj(void){ Val v; memset(&v,0,sizeof(v)); v.tag=V_OBJ; v.o=(Obj*)calloc(1,sizeof(Obj)); if(v.o) v.o->ref=1; return v; }
static Val* obj_get_ref(Val*o, const char*k){ if(!o||o->tag!=V_OBJ||!o->o||!k) return NULL; for(int i=0;i<o->o->n;i++){ if(o->o->k[i] && strcmp(o->o->k[i],k)==0) return &o->o->v[i]; } return NULL; }
/* Native object handles are __ltng_objh: strings; interpreter marks handle-valued
 * V_OBJ elements from nested object literals with \001objh. */
static int is_objh_handle(const Val*v){
    if(!v) return 0;
    if(v->tag==V_STR && v->s) return strncmp(v->s,"__ltng_objh:",12)==0 || strncmp(v->s,"__ltng_obj:",11)==0;
    if(v->tag==V_OBJ && v->o) return obj_get_ref((Val*)v,"\001objh")!=NULL;
    return 0;
}
static void obj_set(Val*o, const char*k, Val v){ if(!o||o->tag!=V_OBJ||!o->o||!k){ vfree(&v); return; } for(int i=0;i<o->o->n;i++){ if(o->o->k[i] && strcmp(o->o->k[i],k)==0){ vfree(&o->o->v[i]); o->o->v[i]=v; return; } } if(o->o->n>=o->o->cap){ int nc=o->o->cap?o->o->cap*2:8; char **nk=(char**)realloc(o->o->k, sizeof(char*)*(size_t)nc); Val *nv=(Val*)realloc(o->o->v, sizeof(Val)*(size_t)nc); if(!nk||!nv){ vfree(&v); return; } o->o->k=nk; o->o->v=nv; o->o->cap=nc; } o->o->k[o->o->n]=Sdup(k); o->o->v[o->o->n]=v; o->o->n++; }


static void varr_push(Val *arr, Val item){ if(!arr||arr->tag!=V_ARR||!arr->a){ vfree(&item); return; } if(arr->a->n>=arr->a->cap){ int nc=arr->a->cap?arr->a->cap*2:8; Val*nv=(Val*)realloc(arr->a->v,nc*sizeof(Val)); if(!nv){ vfree(&item); return; } arr->a->v=nv; arr->a->cap=nc; } arr->a->v[arr->a->n++]=item; }
static Val vcopy(const Val *v){ Val r; memset(&r,0,sizeof(r)); if(!v) return Vnull(); r.tag=v->tag; r.i=v->i; r.f=v->f; r.numf=v->numf; r.s=Sdup(v->s); r.a=v->a; r.o=v->o; r.fn=v->fn; return r; }

static void varr_ensure_pipe(Val *v){
    if(!v || v->tag!=V_STR || !v->s) return;
    if(strchr(v->s,'|')){
        Val arr = Varr();
        char *tmp=Sdup(v->s); char *save=NULL; char *tok=strtok_r(tmp,"|",&save);
        while(tok){
            if(arr.a){
                if(arr.a->n>=arr.a->cap){ int nc=arr.a->cap?arr.a->cap*2:8; Val*nv=(Val*)realloc(arr.a->v,nc*sizeof(Val)); if(nv){arr.a->v=nv; arr.a->cap=nc;} }
                if(arr.a->n < arr.a->cap){
                    const char *t=tok; while(*t==1) t++;
                    int simple_num=1; const char *q=t; if(*q=='-'||*q=='+') q++; if(!*q) simple_num=0;
                    for(const char *qq=q; *qq; qq++){ if(!(isdigit((unsigned char)*qq)||*qq=='.')) { simple_num=0; break; } }
                    if(strcmp(t,"true")==0) arr.a->v[arr.a->n++]=Vbool(1);
                    else if(strcmp(t,"false")==0) arr.a->v[arr.a->n++]=Vbool(0);
                    else if(simple_num) { if(strchr(t,'.')) arr.a->v[arr.a->n++]=Vfloat(atof(t)); else arr.a->v[arr.a->n++]=Vint(atoll(t)); }
                    else arr.a->v[arr.a->n++]=Vstr(t);
                }
            }
            tok=strtok_r(NULL,"|",&save);
        }
        free(tmp);
        free(v->s); v->s=NULL;
        v->tag=V_ARR; v->a=arr.a;
        return;
    }
    /* Comma-space serialized array (vtos output like "1, 2, 3" or "a, b"). */
    if(strstr(v->s,", ")){
        Val arr = Varr();
        char *tmp=Sdup(v->s); char *save=NULL; char *tok=strtok_r(tmp,",",&save);
        while(tok){
            while(*tok==' '||*tok=='\t') tok++;
            char *endp=tok+strlen(tok); while(endp>tok && (endp[-1]==' '||endp[-1]=='\t')) endp--; *endp=0;
            if(arr.a && *tok){
                if(arr.a->n>=arr.a->cap){ int nc=arr.a->cap?arr.a->cap*2:8; Val*nv=(Val*)realloc(arr.a->v,nc*sizeof(Val)); if(nv){arr.a->v=nv; arr.a->cap=nc;} }
                if(arr.a->n < arr.a->cap){
                    int simple_num=1; const char *q=tok; if(*q=='-'||*q=='+') q++; if(!*q) simple_num=0;
                    for(const char *qq=q; *qq; qq++){ if(!(isdigit((unsigned char)*qq)||*qq=='.')) { simple_num=0; break; } }
                    if(strcmp(tok,"true")==0) arr.a->v[arr.a->n++]=Vbool(1);
                    else if(strcmp(tok,"false")==0) arr.a->v[arr.a->n++]=Vbool(0);
                    else if(simple_num) { if(strchr(tok,'.')) arr.a->v[arr.a->n++]=Vfloat(atof(tok)); else arr.a->v[arr.a->n++]=Vint(atoll(tok)); }
                    else arr.a->v[arr.a->n++]=Vstr(tok);
                }
            }
            tok=strtok_r(NULL,",",&save);
        }
        free(tmp);
        free(v->s); v->s=NULL;
        v->tag=V_ARR; v->a=arr.a;
    }
}

static int interp_is_num_str(const char *s){
    if(!s||!*s) return 0;
    const char *p=s; if(*p=='-'||*p=='+') p++;
    int had=0,dot=0;
    for(;*p;p++){ if(isdigit((unsigned char)*p)) had=1; else if(*p=='.'&&!dot) dot=1; else return 0; }
    return had;
}
/* Match _ltng_is_numstr in generated C: full-string strtod with trailing space. */
static int interp_is_numstr_c(const char *s){
    if(!s||!*s) return 0;
    char *end=NULL; strtod(s,&end);
    if(end==s) return 0;
    while(*end && isspace((unsigned char)*end)) end++;
    return *end==0;
}
static double vton(const Val*v){ if(!v) return 0; switch(v->tag){case V_INT:return (double)v->i;case V_FLOAT:return v->f;case V_NUM:return v->numf?v->f:(double)v->i;case V_BOOL:return v->i?1.0:0.0;case V_STR:return v->s?atof(v->s):0.0;default:return 0;} }
static long long vtoi(const Val*v){ if(!v) return 0; if(v->tag==V_INT) return v->i; if(v->tag==V_NUM && !v->numf) return v->i; return (long long)vton(v); }
static int vtruth(const Val*v){ if(!v) return 0; switch(v->tag){case V_BOOL:case V_INT:return v->i!=0;case V_FLOAT:return v->f!=0.0;case V_NUM:return v->numf?(v->f!=0.0):(v->i!=0);case V_STR:return v->s && v->s[0] && strcmp(v->s,"0")!=0 && strcmp(v->s,"false")!=0;case V_NULL:return 0;default:return 1;} }
static const char *r_basename(const char *p){
    if(!p) return "<input>";
    const char *b=p; for(const char *q=p; *q; q++){ if(*q=='/'||*q=='\\') b=q+1; }
    return b[0]?b:"<input>";
}
static const char *ws(const char *p);
static int only_closers(const char *p,const char *end){
    if(!p||!end||p>end) return 0;
    for(;p<end;p++){ if(*p!=')'&&*p!=' '&&*p!='\t'&&*p!='\n'&&*p!='\r') return 0; }
    return 1;
}
static int is_direct_lowered_call(const char *p){
    p=ws(p);
    if(!p||!(*p) || !(isalpha((unsigned char)*p)||*p=='_')) return 0;
    while(isalnum((unsigned char)*p)||*p=='_') p++;
    p=ws(p);
    if(*p!='(') return 0;
    p=ws(p+1);
    return strncmp(p,"_ltng_v_null()",14)==0;
}


static void trace_push(R*rt,const char*name,int line,int col){
    if(!rt || rt->trace_depth>=32) return;
    snprintf(rt->trace_names[rt->trace_depth],sizeof(rt->trace_names[0]),"%s",name?name:"?");
    rt->trace_lines[rt->trace_depth]=line; rt->trace_cols[rt->trace_depth]=col; rt->trace_depth++;
}
static void lowered_line_col(const char *p, int *line, int *col){
    *line=0; *col=0;
    if(!p) return;
    const char *m=strstr(p,"_ltng_v_null()");
    if(!m) return;
    const char *q=m+14; q=ws(q);
    if(*q==','){ q++; q=ws(q); char *e=NULL; long l=strtol(q,&e,10); if(e&&e!=q){ *line=(int)l; q=ws(e); if(*q==','){ q++; q=ws(q); e=NULL; long c=strtol(q,&e,10); if(e&&e!=q) *col=(int)c; } } }
}
static void build_trace(R*rt,int line,int col){
    rt->err_trace[0]=0;
    if(rt->trace_depth<=0){ snprintf(rt->err_trace,sizeof(rt->err_trace),"  at <top-level> (%s:%d:%d)\n", r_basename(rt->path), line, col); return; }
    {
        int i=rt->trace_depth-1;
        snprintf(rt->err_trace,sizeof(rt->err_trace),"  at %s (%s:%d:%d)\n", rt->trace_names[i], r_basename(rt->path), line, col);
        for(i=i-1;i>=0;i--){
            char ln[256]; size_t tl=strlen(rt->err_trace);
            if(tl+sizeof(ln)>=sizeof(rt->err_trace)) break;
            snprintf(ln,sizeof(ln),"  at %s (%s:%d:%d)\n", rt->trace_names[i], r_basename(rt->path), rt->trace_lines[i+1], rt->trace_cols[i+1]);
            strcat(rt->err_trace, ln);
        }
    }
}
static void rt_throw(R*rt,const char*typ,const char*msg,int line,int col){
    const char *t=(typ&&typ[0])?typ:"Error";
    const char *m=msg?msg:"";
    const char *fn=(rt->cur_func&&rt->cur_func[0])?rt->cur_func:"main";
    if(line<=0) line = rt->cur_line>0?rt->cur_line:1;
    if(col<=0) col = rt->cur_col>0?rt->cur_col:1;
    snprintf(rt->err_type,sizeof(rt->err_type),"%s",t);
    snprintf(rt->err_msg,sizeof(rt->err_msg),"%s",m);
    snprintf(rt->err,sizeof(rt->err),"%s",m);
    snprintf(rt->err_func,sizeof(rt->err_func),"%s",fn);
    /* full native-style trace: innermost frame uses throw site, callers use call sites */
    build_trace(rt, line, col);
    rt->flow=FL_ERR;
}

static void coerce_return_type(ASTNode*fn, Val*out);
static char *vtos(const Val*v){
    char b[64]; if(!v) return Sdup("");
    switch(v->tag){
        case V_INT:snprintf(b,sizeof(b),"%lld",v->i);return Sdup(b);
        case V_FLOAT:snprintf(b,sizeof(b),"%.15g",v->f);return Sdup(b);
        case V_NUM: if(!v->numf){snprintf(b,sizeof(b),"%lld",v->i);return Sdup(b);} snprintf(b,sizeof(b),"%g",v->f);return Sdup(b);
        case V_BOOL:return Sdup(v->i?"true":"false");
        case V_STR:return Sdup(v->s?v->s:"");
        case V_NULL:return Sdup("null");
        case V_ARR:{
            if(!v->a) return Sdup("");
            size_t cap=32; char *out=(char*)malloc(cap); size_t oi=0; out[0]=0;
            for(int i=0;i<v->a->n;i++){
                char *it=vtos(&v->a->v[i]); size_t il=strlen(it);
                size_t need=oi+il+3; if(need>cap){ while(need>cap) cap*=2; char *nb=(char*)realloc(out,cap); if(!nb){ free(it); break; } out=nb; }
                if(i>0){ out[oi++]=','; out[oi++]=' '; }
                memcpy(out+oi,it,il); oi+=il; out[oi]=0; free(it);
            }
            return out;
        }
        case V_OBJ:return Sdup("object");
        default:return Sdup("");
    }
}

static Val eval_expr(R*rt, Env*e, const char*ex); /* ensure visible */
static char *interp_string(R*rt, Env*e, const char *s){
    if(!s) return Sdup("");
    if(!strstr(s, "{(")) return Sdup(s);
    size_t cap=strlen(s)*2+32; char *out=(char*)malloc(cap); size_t oi=0;
    for(size_t i=0; s[i];){
        if(s[i]=='\\' && s[i+1]=='{' && s[i+2]=='('){
            if(oi+3>=cap){ cap*=2; char*nb=(char*)realloc(out,cap); if(!nb) break; out=nb; }
            out[oi++]='{'; out[oi++]='('; i+=3; continue;
        }
        if(s[i]=='{' && s[i+1]=='('){
            int depth=0; size_t j=i+2; int inq=0; char qc=0;
            for(; s[j]; j++){
                char c=s[j];
                if(inq){ if(c=='\\' && s[j+1]){ j++; continue; } if(c==qc) inq=0; continue; }
                if(c=='"'||c=='\''){ inq=1; qc=c; continue; }
                if(c=='(') depth++;
                if(c==')'){ if(depth==0 && s[j+1]=='}'){ break; } if(depth>0) depth--; }
            }
            if(s[j]==')' && s[j+1]=='}'){
                size_t elen = j - (i+2);
                char *expr=(char*)malloc(elen+1); memcpy(expr, s+i+2, elen); expr[elen]=0;
                Val v = eval_expr(rt,e,expr);
                char *vs = vtos(&v);
                size_t vl=strlen(vs);
                while(oi+vl+1>=cap){ cap*=2; char*nb=(char*)realloc(out,cap); if(!nb){ out[oi]=0; free(expr); free(vs); vfree(&v); return out; } out=nb; }
                memcpy(out+oi,vs,vl); oi+=vl;
                free(expr); free(vs); vfree(&v);
                i = j+2;
                continue;
            }
        }
        if(oi+2>=cap){ cap*=2; char*nb=(char*)realloc(out,cap); if(!nb) break; out=nb; }
        out[oi++]=s[i++];
    }
    out[oi]=0; return out;
}

static Env *env_new(Env*p){ Env*e=(Env*)calloc(1,sizeof(Env)); e->parent=p; return e; }
static void env_free(Env*e){ if(!e) return; for(int i=0;i<e->n;i++){ free(e->b[i].name); vfree(&e->b[i].v);} free(e->b); free(e);} 
static Bind *env_find_local(Env*e,const char*n){ if(!e||!n) return NULL; for(int i=0;i<e->n;i++) if(strcmp(e->b[i].name,n)==0) return &e->b[i]; return NULL; }
static Bind *env_find(Env*e,const char*n){ for(Env*c=e;c;c=c->parent){ Bind*b=env_find_local(c,n); if(b) return b; } return NULL; }
static Bind *env_def(Env*e,const char*n,Val v,int is_const,int is_locked){ Bind*b=env_find_local(e,n); if(b){ vfree(&b->v); b->v=v; b->is_const=is_const; b->is_locked=is_locked; b->cap_box=-1; return b; } if(e->n>=e->cap){ int nc=e->cap?e->cap*2:16; Bind*nb=(Bind*)realloc(e->b,nc*sizeof(Bind)); if(!nb){vfree(&v);return NULL;} e->b=nb; e->cap=nc; } e->b[e->n].name=Sdup(n); e->b[e->n].v=v; e->b[e->n].is_const=is_const; e->b[e->n].is_locked=is_locked; e->b[e->n].cap_box=-1; e->n++; return &e->b[e->n-1]; }
static char **g_cap_boxes=NULL; static int g_cap_n=0, g_cap_cap=0;
static void cap_boxes_reset(void){ for(int i=0;i<g_cap_n;i++) free(g_cap_boxes[i]); free(g_cap_boxes); g_cap_boxes=NULL; g_cap_n=0; g_cap_cap=0; }
static int cap_box_new(const char *val){
    if(g_cap_n>=g_cap_cap){ int nc=g_cap_cap?g_cap_cap*2:32; char **nb=(char**)realloc(g_cap_boxes,nc*sizeof(char*)); if(!nb) return -1; g_cap_boxes=nb; g_cap_cap=nc; }
    g_cap_boxes[g_cap_n]=Sdup(val?val:""); return g_cap_n++;
}
static const char *cap_box_get(int id){ return (id>=0 && id<g_cap_n && g_cap_boxes[id]) ? g_cap_boxes[id] : ""; }
static void cap_box_set(int id, const char *val){
    if(id<0 || id>=g_cap_n || !g_cap_boxes[id]) return;
    char *nv=Sdup(val?val:""); free(g_cap_boxes[id]); g_cap_boxes[id]=nv;
}
static void bind_captures(Env *local, const char *cp){
    while(cp && *cp){
        const char *n0=cp; while(*cp && *cp!='\002' && *cp!='\003' && *cp!='\001') cp++;
        char cvn[256]={0}; size_t cvnl=(size_t)(cp-n0); if(cvnl>=sizeof(cvn)) cvnl=sizeof(cvn)-1; memcpy(cvn,n0,cvnl); cvn[cvnl]=0;
        char *cvv=Sdup(""); int box=-1;
        if(*cp=='\002'){
            cp++; const char *v0=cp; while(*cp && *cp!='\001') cp++;
            size_t cvvl=(size_t)(cp-v0); char *tmp=(char*)malloc(cvvl+1);
            if(tmp){ memcpy(tmp,v0,cvvl); tmp[cvvl]=0; free(cvv); cvv=tmp; }
        } else if(*cp=='\003'){
            cp++; char *e2=NULL; long id=strtol(cp,&e2,10);
            if(e2 && e2!=cp && id>=0 && id<g_cap_n){ box=(int)id; const char *bv=cap_box_get(box); free(cvv); cvv=Sdup(bv?bv:""); cp=e2; }
            while(*cp && *cp!='\001') cp++;
        }
        if(cvn[0]){ Bind *b=env_def(local,cvn,Vstr(cvv),0,0); if(b) b->cap_box=box; }
        free(cvv);
        if(*cp=='\001') cp++;
    }
}
static void env_set(Env*e,const char*n,Val v){ Bind*b=env_find(e,n); if(b){ if(!b->is_const){ vfree(&b->v); b->v=v; if(b->cap_box>=0){ char *sv=vtos(&b->v); cap_box_set(b->cap_box,sv); free(sv); } } else vfree(&v); return; } env_def(e,n,v,0,0); }
static int env_unset(Env*e,const char*n){ for(Env*c=e;c;c=c->parent){ for(int i=0;i<c->n;i++) if(strcmp(c->b[i].name,n)==0){ free(c->b[i].name); vfree(&c->b[i].v); c->b[i]=c->b[c->n-1]; memset(&c->b[c->n-1],0,sizeof(Bind)); c->n--; return 1; } } return 0; }

static const char*ws(const char*p){ while(p&&(*p==' '||*p=='\t'||*p=='\n'||*p=='\r')) p++; return p; }
static char *ident_tok(const char**pp){ const char*p=*pp; if(!isalpha((unsigned char)*p) && *p!='_') return NULL; const char*s=p; while(isalnum((unsigned char)*p)||*p=='_') p++; size_t n=(size_t)(p-s); char*r=(char*)malloc(n+1); memcpy(r,s,n); r[n]=0; *pp=p; return r; }

static Val eval_expr(R*rt, Env*e, const char*ex);
static Val eval_node(R*rt, Env*e, ASTNode*n);
static void exec_list(R*rt, Env*e, ASTNode*n);
static ASTNode *find_func(R*rt, const char*name){
    if(!rt||!rt->prog||!name) return NULL;
    for(ASTNode*f=rt->prog->functions; f; f=f->next){ if(f->name && strcmp(f->name,name)==0) return f; }
    return NULL;
}

static Val call_func_node(R*rt, Env*global_parent, ASTNode*call);
static Val call_fn_by_name(R*rt, Env*e, const char*name, int argc, Val*argv);
static void bind_obj_fields_flat(Env*local, const char*param, Val*pv, int depth);
static Val eval_expr_p(R*rt, Env*e, const char**pp);
static Val eval_expr(R*rt, Env*e, const char*ex);
static Val try_eval_lowered_call(R*rt, Env*e, const char *lowered);
static Val try_eval_synced_cexpr(R *rt, Env *e, const char *expr);
static int eval_wrapped_array_arg(R*rt, Env*e, const char *arg, Val *out);
static int eval_lowered_fmt_var(R*rt, Env*e, const char *body, const char *var, Val *out);
static int eval_indexed_nested_elem(R*rt, Env*e, const char *body, Val *out);
static void coerce_param_type(ASTNode*param, Val*inout);
static int fn_return_hint(ASTNode*fn);
static void box_like_native(Val *out, int type_hint);
static int try_eval_indirect_call_expr(R*rt, Env*e, const char *lowered, Val *out, ASTNode **out_fn);
#define CLEAR_PARSE_FAIL(rt,args,argc) do { \
    if((rt)->flow==FL_ERR){ for(int _pf_i=0;_pf_i<(argc);_pf_i++) vfree(&(args)[_pf_i]); return Vnull(); } \
    (rt)->flow=FL_NONE; (rt)->err[0]=0; \
} while(0)

static int count_substr(const char *s,const char *needle){
    int n=0; size_t m;
    if(!s||!needle||!*needle) return 0;
    m=strlen(needle);
    while((s=strstr(s,needle))!=NULL){ n++; s+=m; }
    return n;
}

/* Count only the outer variadic-argument segments. Nested variadic calls are
 * consumed as part of an outer _ltng_v_cstr(...) argument and must not be
 * mistaken for additional arguments to the current call. */
static int count_vfmt_segments(const char *s){
    const char *needle="_ltng_ds_fmt(\"%s\", _ltng_v_cstr(";
    int n=0;
    while(s && (s=strstr(s,needle))!=NULL){
        const char *inner=s+strlen(needle);
        int depth=1; const char *qe=inner;
        while(*qe && depth>0){
            if(*qe=='(') depth++;
            else if(*qe==')'){ depth--; if(depth==0) break; }
            qe++;
        }
        if(*qe!=')') break;
        n++; s=qe+1;
    }
    return n;
}

/* Return pointer just past a GNU statement expression ({ ... }) at expr,
 * regardless of any trailing tokens (for embedded statement expressions). */
static const char *stmt_expr_end(const char *expr){
    if(!expr || expr[0]!='(' || expr[1]!='{') return NULL;
    const char *q=expr+2; int depth=1;
    while(*q && depth>0){
        if(*q=='"'){ q++; while(*q && *q!='"'){ if(*q=='\\'&&q[1]) q+=2; else q++; } if(*q=='"') q++; continue; }
        if(*q=='\''){ q++; if(*q=='\\'&&q[1]) q+=2; else if(*q) q++; if(*q=='\'') q++; continue; }
        if(*q=='{'){ depth++; q++; continue; }
        if(*q=='}'){ depth--; q++; if(depth==0) break; continue; }
        q++;
    }
    if(depth!=0 || *q!=')') return NULL;
    return q+1;
}

/* Find the end of a top-level GNU statement expression ({ ... }). */
static int stmt_expr_span(const char *expr,const char **endp){
    const char *p=ws(expr);
    if(!p || p[0]!='(' || p[1]!='{') return 0;
    const char *q=p+2; int depth=1;
    while(*q && depth>0){
        if(*q=='"'){ q++; while(*q && *q!='"'){ if(*q=='\\'&&q[1]) q+=2; else q++; } if(*q=='"') q++; continue; }
        if(*q=='\''){ q++; if(*q=='\\'&&q[1]) q+=2; else if(*q) q++; if(*q=='\'') q++; continue; }
        if(*q=='{'){ depth++; q++; continue; }
        if(*q=='}'){ depth--; q++; if(depth==0) break; continue; }
        q++;
    }
    if(depth!=0 || *q!=')') return 0;
    q++;
    if(*ws(q)) return 0;
    if(endp) *endp=q;
    return 1;
}

/* Evaluate the literal/simple index assigned to __i0 by array-access lowering.
 * Returns 1 on success, 0 when the shape is unsupported, and -1 when the index
 * expression raised a catchable runtime error. Reject lowered helper bodies,
 * nested stmt-exprs and partial parses: those must stay on the fallback path
 * instead of risking a wrong native value. */
/* Coerce a value being stored into a homogeneous numeric array to match the
 * array's existing element type (native arrays preserve homogeneous dtype). */
static void coerce_arr_elem_store(Val *arr, Val *v){
    if(!arr || arr->tag!=V_ARR || !arr->a || arr->a->n<=0 || !v) return;
    int all_int=1, all_float=1, all_bool=1;
    for(int i=0;i<arr->a->n;i++){
        VTag t=arr->a->v[i].tag;
        if(t!=V_INT) all_int=0;
        if(t!=V_FLOAT) all_float=0;
        if(t!=V_BOOL) all_bool=0;
    }
    if(all_int){
        if(v->tag==V_INT) return;
        if(v->tag==V_FLOAT){ long long n=(long long)v->f; vfree(v); *v=Vint(n); return; }
        if(v->tag==V_STR){ long long n=atoll(v->s?v->s:"0"); vfree(v); *v=Vint(n); return; }
        if(v->tag==V_BOOL){ long long n=v->i?1:0; vfree(v); *v=Vint(n); return; }
    } else if(all_float){
        if(v->tag==V_FLOAT) return;
        if(v->tag==V_INT){ double d=(double)v->i; vfree(v); *v=Vfloat(d); return; }
        if(v->tag==V_STR){ double d=atof(v->s?v->s:"0"); vfree(v); *v=Vfloat(d); return; }
    } else if(all_bool){
        if(v->tag==V_BOOL) return;
        if(v->tag==V_INT || v->tag==V_FLOAT || v->tag==V_STR){ int b=vtruth(v); vfree(v); *v=Vbool(b); return; }
    }
}

/* Build an object value from the schema registered for NAME and bind
 * flattened NAME__FIELD entries so lowered field reads resolve.
 * A leading \x01 marker on an array element encodes an object literal
 * schema name (codegen materializes it as an _ltng_objh handle); mirror
 * that by materializing the referenced object as a V_OBJ value. */
static Val schema_object_val_d(R*rt, Env*e, const char *name, int depth){
    (void)rt;
    Val obj=Vobj();
    /* Codegen materializes object literals nested in arrays / pushed / set as
     * elements (parser-generated schemas) as real __ltng_objh: handles, while
     * plain object variables are passed to functions as flattened strings. Mark
     * handle-valued objects so lowered _ltng_objh_field follows native
     * handle semantics. */
    if(depth>0 || strncmp(name,"__arr_obj_",10)==0 || strncmp(name,"__push_obj_",11)==0 ||
       strncmp(name,"__aset_obj_",11)==0 || strncmp(name,"__obj_af_",9)==0)
        obj_set(&obj,"\001objh",Vint(1));
    ObjSchema *sc=obj_lookup(name);
    if(!sc || depth>8) return obj;
    for(int i=0;i<sc->count;i++){
        const char *fv = sc->fields[i].value ? sc->fields[i].value : "";
        Val vv=Vnull();
        if(sc->fields[i].type==TYPE_INT) vv=Vint(atoll(fv));
        else if(sc->fields[i].type==TYPE_FLOAT) vv=Vfloat(atof(fv));
        else if(sc->fields[i].type==TYPE_NUM) vv=strchr(fv,'.')?Vfloat(atof(fv)):Vint(atoll(fv));
        else if(sc->fields[i].type==TYPE_BOOL) vv=Vbool(strcmp(fv,"true")==0||strcmp(fv,"1")==0);
        else if(sc->fields[i].type==TYPE_ARRAY){
            vv=Varr();
            char *tmp=Sdup(fv); char *save=NULL; char *tok=strtok_r(tmp,"|",&save);
            while(tok){
                while(*tok==' '||*tok=='\t') tok++;
                char *ep=tok+strlen(tok);
                while(ep>tok && (ep[-1]==' '||ep[-1]=='\t'||ep[-1]=='\r'||ep[-1]=='\n')) ep--;
                *ep=0;
                if(*tok){
                    const char *m=tok; while(*m==1) m++;
                    if(m>tok && *m && depth<8 && obj_lookup(m)){
                        varr_push(&vv, schema_object_val_d(rt,e,m,depth+1));
                    } else {
                        int isnum=1; const char *q=tok; if(*q=='-'||*q=='+') q++;
                        if(!*q) isnum=0;
                        for(const char *z=q; *z; z++){ if(!(isdigit((unsigned char)*z)||*z=='.')){ isnum=0; break; } }
                        if(isnum){ if(strchr(tok,'.')) varr_push(&vv,Vfloat(atof(tok))); else varr_push(&vv,Vint(atoll(tok))); }
                        else if(strcmp(tok,"true")==0) varr_push(&vv,Vbool(1));
                        else if(strcmp(tok,"false")==0) varr_push(&vv,Vbool(0));
                        else varr_push(&vv,Vstr(tok));
                    }
                }
                tok=strtok_r(NULL,"|",&save);
            }
            free(tmp);
        } else if(sc->fields[i].type==TYPE_OBJECT){
            char fnm2[512];
            const char *subname = (fv && fv[0]) ? fv : fnm2;
            if(!(fv && fv[0])) { char *_mf=mangle_name_alloc(sc->fields[i].name); snprintf(fnm2,sizeof(fnm2),"%s__%s", name, _mf?_mf:""); free(_mf); }
            vv = schema_object_val_d(rt,e,subname,depth+1);
        } else {
            size_t fl=strlen(fv);
            if(fl>=2 && fv[0]=='"' && fv[fl-1]=='"'){
                char *u=(char*)malloc(fl-1);
                if(u){ memcpy(u,fv+1,fl-2); u[fl-2]=0; vv=Vstr(u); free(u); }
                else vv=Vstr(fv);
            } else vv=Vstr(fv);
        }
        obj_set(&obj, sc->fields[i].name, vcopy(&vv));
        {
            char fnm[512]; char *_mf=mangle_name_alloc(sc->fields[i].name); snprintf(fnm,sizeof(fnm),"%s__%s", name, _mf?_mf:""); free(_mf);
            env_def(e, fnm, vcopy(&vv), 0, 0);
        }
        vfree(&vv);
    }
    return obj;
}
static Val schema_object_val(R*rt, Env*e, const char *name){
    return schema_object_val_d(rt,e,name,0);
}

/* Resolve a lowered flattened identifier to its bound array value.
 * Handles a plain env name (NAME) and flattened object fields (OBJ__FIELD,
 * bound during object-schema assignment). */
static Val* lowered_array_ref(R*rt, Env*e, const char *name){
    (void)rt;
    if(!name || !name[0]) return NULL;
    Bind *b=env_find(e,name);
    if(b) return &b->v;
    char obuf[256]; size_t nl=strlen(name);
    if(nl>=sizeof(obuf)) return NULL;
    for(size_t i=1;i+2<nl;i++){
        if(name[i]=='_' && name[i+1]=='_'){
            memcpy(obuf,name,i); obuf[i]=0;
            Bind *ob=env_find(e,obuf);
            if(ob && ob->v.tag==V_OBJ){
                Val *fv=obj_get_ref(&ob->v, name+i+2);
                if(fv) return fv;
            }
        }
    }
    return NULL;
}

/* Handle stmt-expr: length of an unboxed array value.
 * Pattern: ({ _ltng_ah *__ah=_ltng_ah_unbox(NAME); int __l=__ah?__ah->len:0; __l; }) */
static int eval_unbox_len_read(R*rt, Env*e, const char *body, Val *outv){
    (void)rt;
    if(!body || !strstr(body,"_ltng_ah_unbox(") || !strstr(body,"int __l=") || !strstr(body,"__ah->len")) return 0;
    if(strstr(body,"_ltng_arr_get(") || strstr(body,"__ah->d[") || strstr(body,"__ah0->d[")) return 0;
    const char *ub=strstr(body,"_ltng_ah_unbox(");
    const char *p=ws(ub+strlen("_ltng_ah_unbox("));
    if(strncmp(p,"_ltng_",6)==0) return 0; /* compiler temp */
    const char *id0=p; while(isalnum((unsigned char)*p)||*p=='_') p++;
    char vname[256]={0}; size_t vn=(size_t)(p-id0);
    if(vn==0||vn>=sizeof(vname)) return 0;
    memcpy(vname,id0,vn); vname[vn]=0;
    Val *arr=lowered_array_ref(rt,e,vname);
    if(!arr) return 0;
    if(arr->tag==V_STR) varr_ensure_pipe(arr);
    if(arr->tag!=V_ARR || !arr->a) return 0;
    *outv=Vint(arr->a->n);
    return 1;
}

/* Handle stmt-expr: unbox a boxed-array value and read a single element.
 * Patterns:
 *   ({ char *__cur=_ltng_ds_new(x ? x : ""); _ltng_ah *__ah0=_ltng_ah_unbox(__cur); ... __ii=(int)(IDX) ... })
 *   ({ _ltng_ah *__ah=_ltng_ah_unbox(x__bye); ... __i=(int)(IDX) ... __ah->d[__i] ... })
 * Only pure, read-only element reads are handled; 0 means not handled. */
static int eval_unbox_elem_read(R*rt, Env*e, const char *body, Val *outv){
    if(!body || !strstr(body,"_ltng_ah_unbox(")) return 0;
    if(!strstr(body,"_ltng_arr_get(") && !strstr(body,"__ah0->d[") && !strstr(body,"__ah->d[")) return 0;
    if(strstr(body,"_ltng_arr_set(") || strstr(body,"_ltng_obj_set(")) return 0;
    /* Allow only the pure read-only pack/unbox roundtrip form. */
    if(strstr(body,"_ltng_ah_pack(")){
        if(!strstr(body,"_ltng_ah_unbox(_ltng_ah_pack(")) return 0;
        if(strstr(body,"_ltng_arr_push(") || strstr(body,"_ltng_arr_sort(") || strstr(body,"_ltng_arr_reverse(") ||
           strstr(body,"_ltng_arr_insert(") || strstr(body,"_ltng_arr_remove(") || strstr(body,"_ltng_arr_filter(") ||
           strstr(body,"_ltng_arr_map(")) return 0;
    }

    char vname[256]={0};
    /* pack/unbox roundtrip: _ltng_ah_unbox(_ltng_ah_pack(NAME__ah->d, ...)) */
    const char *pack = strstr(body,"_ltng_ah_unbox(_ltng_ah_pack(");
    if(pack){
        const char *p=ws(pack + strlen("_ltng_ah_unbox(_ltng_ah_pack("));
        const char *id0=p; while(isalnum((unsigned char)*p)||*p=='_') p++;
        size_t vn=(size_t)(p-id0);
        if(vn==0||vn>=sizeof(vname)) return 0;
        memcpy(vname,id0,vn); vname[vn]=0;
        char *sfx=strstr(vname,"__ah"); if(sfx) *sfx=0;
    } else {
        const char *dn=strstr(body,"_ltng_ah_unbox(_ltng_ds_new(");
        if(!dn) dn=NULL;
        if(dn){
            const char *p=ws(dn+strlen("_ltng_ah_unbox(_ltng_ds_new("));
            if(*p=='"') return 0;
            const char *id0=p; while(isalnum((unsigned char)*p)||*p=='_') p++;
            size_t vn=(size_t)(p-id0);
            if(vn==0||vn>=sizeof(vname)) return 0;
            memcpy(vname,id0,vn); vname[vn]=0;
        } else {
            /* fallback: _ltng_ds_new(var ? var : "") pattern, but avoid ds_new("") literals */
            const char *dn2=body;
            while((dn2=strstr(dn2,"_ltng_ds_new("))!=NULL){
                const char *p=ws(dn2+strlen("_ltng_ds_new("));
                if(*p=='"'){ dn2+=13; continue; }
                const char *id0=p; while(isalnum((unsigned char)*p)||*p=='_') p++;
                size_t vn=(size_t)(p-id0);
                if(vn>0 && vn<sizeof(vname)){ memcpy(vname,id0,vn); vname[vn]=0; break; }
                dn2+=13;
            }
            if(!vname[0]){
                const char *ub=strstr(body,"_ltng_ah_unbox(");
                const char *p=ws(ub+strlen("_ltng_ah_unbox("));
                if(strncmp(p,"_ltng_",6)==0) return 0; /* compiler temp, not a source var */
                const char *id0=p; while(isalnum((unsigned char)*p)||*p=='_') p++;
                size_t vn=(size_t)(p-id0);
                if(vn==0||vn>=sizeof(vname)) return 0;
                memcpy(vname,id0,vn); vname[vn]=0;
            }
        }
    }
    if(!vname[0]) return 0;

    /* index init: __i/__ii/__ci0 = (int)(EXPR); spaces around '=' optional */
    static const char *keys[]={ "__ii=(int)(", "__ii = (int)(", "__i=(int)(", "__i = (int)(", "__ci0=(int)(", "__ci0 = (int)(" };
    const char *im=NULL;
    for(size_t k=0;k<sizeof(keys)/sizeof(keys[0]);k++){ im=strstr(body,keys[k]); if(im) break; }
    if(!im) return 0;
    const char *q=strstr(im,"(int)(");
    if(!q) return 0;
    q+=strlen("(int)("); q=ws(q);
    int depth=1; const char *end=q;
    while(*end){ if(*end=='(') depth++; else if(*end==')'){ depth--; if(depth==0) break; } else if(*end==';'||*end=='{'||*end=='}') return 0; end++; }
    if(depth!=0||end==q) return 0;
    char ibuf[512]; size_t in=(size_t)(end-q);
    if(in==0||in>=sizeof(ibuf)) return 0;
    memcpy(ibuf,q,in); ibuf[in]=0;
    if(strstr(ibuf,"_ltng_")||strstr(ibuf,"({")) return 0;
    const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep); ep=ws(ep);
    if(rt->flow!=FL_NONE || *ep!=0){ vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0; return 0; }
    long long idx=vtoi(&iv); vfree(&iv);

    Val *arr=lowered_array_ref(rt,e,vname);
    if(!arr) return 0;
    if(arr->tag==V_STR) varr_ensure_pipe(arr);
    if(arr->tag!=V_ARR || !arr->a) return 0;
    if(idx==0){ rt_throw(rt,"Error","Array index 0 is invalid (1-based indexing)",0,0); return -1; }
    long long i0 = idx>0?idx-1:(long long)arr->a->n+idx;
    if(i0<0 || i0>=arr->a->n){ *outv=Vstr(""); return 1; }
    *outv=vcopy(&arr->a->v[i0]);
    return 1;
}

/* Resolve the indexed element of a nested array in a lowered stmt-expr:
 * ({ int __i0 = (int)(IDX); ... __i0 + (ROOT__ah->len); ...
 *     const char *__av = _ltng_arr_get(ROOT__ah->d, ROOT__ah->len, __idx);
 *     _ltng_ah *__ah=_ltng_ah_unbox(__av); ... })
 * Returns 1 and sets *outv to the element value (independent copy) if the
 * element is an array; 0 if the shape is not recognized / unsafe. */
static int eval_indexed_nested_arr_elem(R*rt, Env*e, const char *body, Val *outv){
    if(!body) return 0;
    const char *ip = strstr(body,"int __i0 = (int)(");
    const char *gp = strstr(body,"_ltng_arr_get(");
    const char *ap = strstr(body,"__i0 + (");
    if(!ip || !gp || !ap) return 0;
    if(strstr(body,"_ltng_arr_push") || strstr(body,"_ltng_arr_set") || strstr(body,"_ltng_arr_pop") ||
       strstr(body,"_ltng_arr_insert") || strstr(body,"_ltng_arr_remove") || strstr(body,"_ltng_arr_sort") ||
       strstr(body,"_ltng_arr_reverse") || strstr(body,"_ltng_arr_slice(")) return 0;
    char rname[256]={0}; size_t ri=0;
    const char *np = ap + strlen("__i0 + (");
    while((isalnum((unsigned char)np[ri])||np[ri]=='_') && ri+1<sizeof(rname)){ rname[ri]=np[ri]; ri++; } rname[ri]=0;
    char *sfx=strstr(rname,"__ah"); if(sfx) *sfx=0;
    Bind *rb=rname[0]?env_find(e,rname):NULL;
    if(!rb || (rb->v.tag!=V_ARR && rb->v.tag!=V_STR)) return 0;
    Val root=vcopy(&rb->v);
    if(root.tag==V_STR) varr_ensure_pipe(&root);
    if(root.tag!=V_ARR || !root.a){ vfree(&root); return 0; }
    ip += strlen("int __i0 = (int)(");
    int d=1; const char *q=ip;
    while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
    char ibuf[256]; size_t il=(size_t)(q-ip);
    int ok=0;
    if(il>0 && il<sizeof(ibuf)){
        memcpy(ibuf,ip,il); ibuf[il]=0;
        const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
        if(rt->flow==FL_NONE && *ws(ep)==0){
            long long idx=vtoi(&iv); vfree(&iv);
            long long i0 = idx>0?idx-1:(long long)root.a->n+idx;
            Val el = (idx!=0 && i0>=0 && i0<root.a->n) ? vcopy(&root.a->v[i0]) : Vnull();
            if(el.tag==V_STR) varr_ensure_pipe(&el);
            if(el.tag==V_ARR && el.a){ *outv=el; ok=1; }
            else vfree(&el);
        } else { vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0; }
    }
    vfree(&root);
    return ok;
}

/* Resolve a chained indexed nested array path in a lowered stmt-expr:
 * ({ int __i0 = (int)(I0); ... __i0 + (ROOT__ah->len); ...
 *     int __ii1 = (int)(I1); ... int __ii2 = (int)(I2); ... })
 * Returns 1 and sets *out to the resolved V_ARR element; 2 if an index is
 * out of bounds (native yields empty string); 0 if shape is not recognized. */
static int eval_chained_index_path(R*rt, Env*e, const char *body, Val *out){
    if(!body) return 0;
    const char *ap=strstr(body,"__i0 + (");
    if(!ap) return 0;
    ap += strlen("__i0 + (");
    char rname[256]={0}; size_t ri=0;
    while((isalnum((unsigned char)ap[ri])||ap[ri]=='_') && ri+1<sizeof(rname)){ rname[ri]=ap[ri]; ri++; } rname[ri]=0;
    char *sfx=strstr(rname,"__ah"); if(sfx) *sfx=0;
    Bind *rb=rname[0]?env_find(e,rname):NULL;
    if(!rb || (rb->v.tag!=V_ARR && rb->v.tag!=V_STR)) return 0;
    Val cur=vcopy(&rb->v);
    if(cur.tag==V_STR) varr_ensure_pipe(&cur);
    if(cur.tag!=V_ARR || !cur.a){ vfree(&cur); return 0; }
    int level=0;
    for(int k=0;k<8;k++){
        char key[48];
        if(k==0) snprintf(key,sizeof(key),"int __i0 = (int)(");
        else snprintf(key,sizeof(key),"__ii%d = (int)(", k);
        const char *m=strstr(body,key);
        if(!m){ if(k==0){ vfree(&cur); return 0; } break; }
        const char *ip=m+strlen(key);
        int d=1; const char *q=ip;
        while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
        char ibuf[256]; size_t il=(size_t)(q-ip);
        if(il==0 || il>=sizeof(ibuf)){ vfree(&cur); return 0; }
        memcpy(ibuf,ip,il); ibuf[il]=0;
        const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
        if(rt->flow!=FL_NONE || *ws(ep)!=0){ vfree(&iv); vfree(&cur); rt->flow=FL_NONE; rt->err[0]=0; return 0; }
        long long idx=vtoi(&iv); vfree(&iv);
        long long i0=idx>0?idx-1:(long long)cur.a->n+idx;
        if(idx==0 || i0<0 || i0>=cur.a->n){ vfree(&cur); return 2; }
        Val nxt=vcopy(&cur.a->v[i0]);
        if(nxt.tag==V_STR) varr_ensure_pipe(&nxt);
        vfree(&cur); cur=nxt; level++;
        if(cur.tag!=V_ARR || !cur.a) return 2;
    }
    if(level<1){ vfree(&cur); return 0; }
    *out=cur;
    return 1;
}

/* Evaluate a mutating method on an indexed nested array (single-level or chained).
 * Lowered shape: ({ int __i0 = (int)(IDX); ... _ltng_arr_get(ROOT__ah->d, ...);
 *   _ltng_ah *__ah=_ltng_ah_unbox(__av); if(__ah){ <one mutating _ltng_arr_* op>;
 *   _ltng_arr_writeback_ah(...); } _ltng_arena_push(__rv); })
 * Interpreter V_ARR values share their Arr* through vcopy, so mutating the
 * resolved target directly preserves the native writeback semantics. */
static int interp_val_numcmp(const Val *a, const Val *b){
    char *sa=vtos(a), *sb=vtos(b);
    const char *x=sa?sa:"", *y=sb?sb:"";
    char *ea=NULL, *eb=NULL;
    double da=strtod(x,&ea), db=strtod(y,&eb);
    int na=(ea && *ea==0 && x && *x);
    int nb=(eb && *eb==0 && y && *y);
    int r;
    if(na && nb) r=(da<db)?-1:((da>db)?1:0);
    else r=strcmp(x,y);
    free(sa); free(sb);
    return r;
}

static int eval_indexed_nested_arr_mut(R*rt, Env*e, const char *body, Val *outv){
    if(!body) return 0;
    if(!strstr(body,"int __i0 = (int)(") || !strstr(body,"_ltng_arr_get(") ||
       !strstr(body,"_ltng_arr_writeback_ah(")) return 0;
    if(strstr(body,"_ltng_call_") || strstr(body,"_ltng_add_")) return 0;
    static const char *ops[]={ "_ltng_arr_push(","_ltng_arr_pop_index(","_ltng_arr_pop(","_ltng_arr_sort(","_ltng_arr_reverse(","_ltng_arr_insert(","_ltng_arr_remove(" };
    const char *op=NULL;
    for(size_t k=0;k<sizeof(ops)/sizeof(ops[0]);k++){
        if(strstr(body,ops[k])){ if(op) return 0; op=ops[k]; }
    }
    if(!op) return 0;
    Val cur=Vnull();
    int cr=eval_chained_index_path(rt,e,body,&cur);
    if(cr!=1) return 0;
    /* Evaluate a lowered _ltng_ds_fmt / _ltng_ds_new temp value assigned in the body. */
    Val val=Vnull(); int gotval=0;
    if(eval_lowered_fmt_var(rt,e,body,"__pv",&val) || eval_lowered_fmt_var(rt,e,body,"__iv",&val)) gotval=1;
    Val result=Vnull();
    if(strcmp(op,"_ltng_arr_push(")==0){
        if(!gotval){ vfree(&cur); vfree(&val); return 0; }
        varr_push(&cur, val); gotval=0;
        char *sv=vtos(&cur.a->v[cur.a->n-1]); result=Vstr(sv?sv:""); free(sv);
    } else if(strcmp(op,"_ltng_arr_pop(")==0){
        if(cur.a->n>0){ cur.a->n--; result=vcopy(&cur.a->v[cur.a->n]); vfree(&cur.a->v[cur.a->n]); }
        else result=Vstr("");
    } else if(strcmp(op,"_ltng_arr_pop_index(")==0 || strcmp(op,"_ltng_arr_remove(")==0){
        const char *m=strstr(body,op)+strlen(op);
        const char *c1=strchr(m,','); const char *c2=c1?strchr(c1+1,','):NULL;
        const char *ip=c2?strstr(c2+1,"(int)("):NULL;
        long long idx=1;
        if(ip){
            ip+=strlen("(int)(");
            int d=1; const char *q=ip;
            while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
            char ibuf[128]; size_t il=(size_t)(q-ip); if(il>=sizeof(ibuf)) il=sizeof(ibuf)-1;
            memcpy(ibuf,ip,il); ibuf[il]=0;
            const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
            if(rt->flow!=FL_NONE || *ws(ep)!=0){ vfree(&iv); vfree(&cur); return 0; }
            idx=vtoi(&iv); vfree(&iv);
        }
        long long i0=idx>0?idx-1:(long long)cur.a->n+idx;
        if(idx!=0 && i0>=0 && i0<cur.a->n){
            result=vcopy(&cur.a->v[i0]);
            vfree(&cur.a->v[i0]);
            memmove(&cur.a->v[i0],&cur.a->v[i0+1],(size_t)(cur.a->n-i0-1)*sizeof(Val));
            cur.a->n--;
        } else result=Vstr("");
    } else if(strcmp(op,"_ltng_arr_sort(")==0){
        for(int i=1;i<cur.a->n;i++){
            Val key=vcopy(&cur.a->v[i]); int j=i-1;
            while(j>=0 && interp_val_numcmp(&cur.a->v[j],&key)>0){
                cur.a->v[j+1]=cur.a->v[j]; j--;
            }
            cur.a->v[j+1]=key;
        }
    } else if(strcmp(op,"_ltng_arr_reverse(")==0){
        for(int i=0,j=cur.a->n-1;i<j;i++,j--){ Val t=cur.a->v[i]; cur.a->v[i]=cur.a->v[j]; cur.a->v[j]=t; }
    } else if(strcmp(op,"_ltng_arr_insert(")==0){
        if(!gotval){ vfree(&cur); vfree(&val); return 0; }
        const char *m=strstr(body,op)+strlen(op);
        const char *c1=strchr(m,','); const char *c2=c1?strchr(c1+1,','):NULL; const char *c3=c2?strchr(c2+1,','):NULL;
        const char *ip=c3?strstr(c3+1,"(int)("):NULL;
        long long idx=1;
        if(ip){
            ip+=strlen("(int)(");
            int d=1; const char *q=ip;
            while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
            char ibuf[128]; size_t il=(size_t)(q-ip); if(il>=sizeof(ibuf)) il=sizeof(ibuf)-1;
            memcpy(ibuf,ip,il); ibuf[il]=0;
            const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
            if(rt->flow!=FL_NONE || *ws(ep)!=0){ vfree(&iv); vfree(&cur); vfree(&val); return 0; }
            idx=vtoi(&iv); vfree(&iv);
        }
        long long i0=idx>0?idx-1:(long long)cur.a->n+idx;
        if(i0<0) i0=0;
        if(i0>cur.a->n) i0=cur.a->n;
        if(cur.a->n>=cur.a->cap){ int nc=cur.a->cap?cur.a->cap*2:8; Val*nv=(Val*)realloc(cur.a->v,nc*sizeof(Val)); if(!nv){ vfree(&cur); vfree(&val); return 0; } cur.a->v=nv; cur.a->cap=nc; }
        memmove(&cur.a->v[i0+1],&cur.a->v[i0],(size_t)(cur.a->n-i0)*sizeof(Val));
        cur.a->v[i0]=val; cur.a->n++; gotval=0;
        char *sv=vtos(&val); result=Vstr(sv?sv:""); free(sv);
    }
    vfree(&val);
    vfree(&cur);
    *outv=result;
    return 1;
}

/* Compute the 0-based flat index from a lowered flattened multi-dimensional
 * index stmt-expr body (shared by arr_get reads and arr_setv writes).
 * Returns 1 and sets *flat on success, 0 if not handled, -1 on runtime error. */
static int eval_multidim_flat_index(R*rt, Env*e, const char *body, long long *flat){
    if(!body) return 0;
    if(!strstr(body,"__i1")) return 0; /* only multi-dim */
    long long idxs[8]; long long dims[8]; int nd=0;
    for(int k=0;k<8;k++){
        char key[24]; snprintf(key,sizeof(key),"__i%d = (int)(", k);
        const char *m=strstr(body,key);
        if(!m){ if(k==0) return 0; break; }
        /* eval source index */
        const char *q=ws(m+strlen(key));
        int depth=1; const char *end=q;
        while(*end){ if(*end=='(') depth++; else if(*end==')'){ depth--; if(depth==0) break; } else if(*end==';'||*end=='{'||*end=='}') return 0; end++; }
        if(depth!=0||end==q) return 0;
        char tmp[1024]; size_t n=(size_t)(end-q); if(n==0||n>=sizeof(tmp)) return 0;
        memcpy(tmp,q,n); tmp[n]=0;
        if(strstr(tmp,"_ltng_")||strstr(tmp,"({")||strchr(tmp,';')) return 0;
        const char *ep=tmp; Val v=eval_expr_p(rt,e,&ep); ep=ws(ep);
        if(rt->flow==FL_ERR){ vfree(&v); return -1; }
        if(rt->flow!=FL_NONE || *ep!=0){ vfree(&v); rt->flow=FL_NONE; rt->err[0]=0; return 0; }
        idxs[k]=vtoi(&v); vfree(&v);
        /* find dim: "__iK = __iK > 0 ? __iK - 1 : __iK + (DIM);" */
        char pat[96]; snprintf(pat,sizeof(pat),"__i%d > 0 ? __i%d - 1 : __i%d + (", k, k, k);
        const char *dm=strstr(body,pat);
        long long dim=0;
        if(dm){
            const char *dp=dm+strlen(pat);
            char dtmp[256]; size_t dn=0; int dd=1;
            while(*dp && dd>0 && dn+1<sizeof(dtmp)){
                if(*dp=='(') dd++;
                else if(*dp==')'){ dd--; if(dd==0) break; }
                dtmp[dn++]=*dp++;
            }
            dtmp[dn]=0;
            if(dd!=0) return 0;
            char *endp=NULL; dim=strtoll(dtmp,&endp,10);
            if(!(endp && *ws(endp)==0)){
                const char *dep=dtmp; Val dv=eval_expr_p(rt,e,&dep); dep=ws(dep);
                if(rt->flow!=FL_NONE || *dep!=0){ vfree(&dv); rt->flow=FL_NONE; rt->err[0]=0; return 0; }
                dim=vtoi(&dv); vfree(&dv);
            }
        } else {
            return 0;
        }
        if(dim<=0) return 0;
        if(idxs[k]==0){
            rt_throw(rt,"Error","Array index 0 is invalid (1-based indexing)",0,0);
            return -1;
        }
        long long norm = idxs[k]>0 ? idxs[k]-1 : idxs[k]+dim;
        if((norm < 0 || norm >= dim) && dim == 1){
            long long norm2 = idxs[k]>0 ? idxs[k]-1 : idxs[k]+2;
            if(norm2 >= 0 && norm2 < 2){ dim = 2; norm = norm2; }
        }
        idxs[k]=norm;
        dims[k]=dim;
        nd++;
    }
    if(nd<2) return 0;

    /* compute flat 0-based index */
    *flat = idxs[0];
    for(int k=1;k<nd;k++) *flat = *flat * dims[k] + idxs[k];
    return 1;
}

/* Evaluate a multi-dimensional flattened arr_get stmt-expr body.
 * Nested arrays are stored flat in the interpreter (same as codegen flattening),
 * so we compute the 0-based flat index and index into the flat V_ARR.
 * Returns 1 and sets *outv on success, 0 if not handled, -1 on runtime error. */
static int eval_multidim_arr_get(R*rt, Env*e, const char *body, Val *outv){
    if(!body) return 0;
    long long flat=0;
    int fr=eval_multidim_flat_index(rt,e,body,&flat);
    if(fr<=0) return fr;

    /* find array name from _ltng_arr_get(name__ah->d, ...) */
    const char *ag=strstr(body,"_ltng_arr_get(");
    if(!ag) return 0;
    const char *ap=ag+strlen("_ltng_arr_get(");
    ap=ws(ap);
    const char *id0=ap; while(isalnum((unsigned char)*ap)||*ap=='_') ap++;
    char aname[256]={0}; size_t an=(size_t)(ap-id0); if(an>=sizeof(aname)) an=sizeof(aname)-1; memcpy(aname,id0,an); aname[an]='\0';
    char *sfx=strstr(aname,"__ah"); if(sfx) *sfx=0;
    Bind *b=env_find(e,aname);
    if(!b) return 0;
    if(b->v.tag==V_STR) varr_ensure_pipe(&b->v);
    if(b->v.tag!=V_ARR || !b->v.a) return 0;

    if(flat<0 || flat>=b->v.a->n){
        if(strstr(body,"atof(")) { *outv=Vfloat(0.0); return 1; }
        if(strstr(body,"atoll(")) { *outv=Vint(0); return 1; }
        *outv=Vstr(""); return 1;
    }
    *outv = vcopy(&b->v.a->v[flat]);
    return 1;
}

static int eval_i0_from_body(R*rt, Env*e, const char *body, long long *out){
    if(!body) return 0;
    /* Multi-dimensional flattened accesses compute a combined __idx; a single
     * __i0 extraction would be wrong. */
    if(strstr(body,"__i1") || strstr(body,"__i2") || strstr(body,"__i3") ||
       strstr(body,"__idx = __i0 *") || strstr(body,"__idx = __idx *"))
        return 0;
    const char *marker=strstr(body,"__i0 = (int)(");
    const char *pfx="__i0 = (int)(";
    if(!marker){ marker=strstr(body,"__ci0 = (int)("); pfx="__ci0 = (int)("; }
    if(!marker) return 0;
    const char *q=ws(marker+strlen(pfx));
    if(!q || !*q) return 0;
    int depth=1; const char *end=q;
    while(*end){
        if(*end=='(') depth++;
        else if(*end==')'){ depth--; if(depth==0) break; }
        else if(*end==';' || *end=='{' || *end=='}') return 0;
        end++;
    }
    if(depth!=0 || end==q) return 0;
    size_t n=(size_t)(end-q);
    if(n==0 || n>=4096) return 0;
    char tmp[4096]; memcpy(tmp,q,n); tmp[n]=0;
    if(strstr(tmp,"_ltng_") || strstr(tmp,"({") || strchr(tmp,';') || strchr(tmp,'{') || strchr(tmp,'}')) return 0;
    const char *ep=tmp; Val v=eval_expr_p(rt,e,&ep); ep=ws(ep);
    if(rt->flow==FL_ERR){ vfree(&v); return -1; }
    if(rt->flow!=FL_NONE || *ep!=0){
        vfree(&v); rt->flow=FL_NONE; rt->err[0]=0;
        return 0;
    }
    *out=vtoi(&v); vfree(&v);
    return 1;
}

/* Statement-expression bodies include their closing '}'. Match an exact
 * trailing statement before that brace. */
static int stmt_tail_is(const char *s,const char *stmt){
    size_t n;
    if(!s||!stmt) return 0;
    n=strlen(stmt);
    if(strncmp(s,stmt,n)!=0) return 0;
    s=ws(s+n);
    if(*s=='}') s=ws(s+1);
    if(*s==')') s=ws(s+1);
    return *s==0;
}

/* Element assignment of a literal with a known container element type lowers
 * to a temporary RHS followed by an explicit atoll/atof coercion. Evaluate
 * only that exact two-statement form. */
static int eval_typed_rhs_stmt_expr(R*rt, Env*e, const char *body, Val *out){
    const char *marker="const char *__ltng_rhs = ";
    const char *p=body?strstr(body,marker):NULL;
    if(!p) return 0;
    p=ws(p+strlen(marker));
    if(!*p) return 0;
    const char *ep=p; Val v=eval_expr_p(rt,e,&ep);
    if(rt->flow==FL_ERR){ vfree(&v); return -1; }
    if(rt->flow!=FL_NONE || ep==p){ vfree(&v); return 0; }
    ep=ws(ep); if(*ep!=';'){ vfree(&v); return 0; }
    ep=ws(ep+1);
    if(stmt_tail_is(ep,"atoll(__ltng_rhs ? __ltng_rhs : \"\");")){
        long long iv=vtoi(&v); vfree(&v); *out=Vint(iv); return 1;
    }
    if(stmt_tail_is(ep,"atof(__ltng_rhs ? __ltng_rhs : \"\");")){
        double dv=vton(&v); vfree(&v); *out=Vfloat(dv); return 1;
    }
    vfree(&v); return 0;
}

/* A read-only array-get stmt-expr may contain only the get helper itself and
 * the explicit index-zero error throw. Any other runtime helper (writeback,
 * ds/obj/ah ops, indirect calls) is unsafe to interpret as a plain read. */
/* Exact suffix: char *__r = _ltng_objh_unbox(__av) ? _ltng_objh_field(__av,"FIELD") : _ltng_str(__av?__av:""); __r; */
static int arr_get_objfield_suffix(const char *body, char *field, size_t flen){
    if(!body || !field || flen==0) return 0;
    field[0]=0;
    const char *p = strstr(body, "_ltng_objh_unbox(__av) ? _ltng_objh_field(__av,\"");
    if(!p) return 0;
    const char *fs = p + strlen("_ltng_objh_unbox(__av) ? _ltng_objh_field(__av,\"");
    const char *fe = strchr(fs,'"');
    if(!fe) return 0;
    size_t n = (size_t)(fe-fs);
    if(n==0 || n+1>flen) return 0;
    const char *tail = fe;
    const char *expect = "\") : _ltng_str(__av?__av:\"\");";
    if(strncmp(tail, expect, strlen(expect))!=0) return 0;
    /* ensure __r is returned and no other unexpected objh/str calls */
    if(!strstr(body, "char *__r = _ltng_objh_unbox(__av)")) return 0;
    if(!strstr(tail, "__r;")) return 0;
    memcpy(field, fs, n); field[n]=0;
    return 1;
}

/* Apply objh_unbox/objh_field/str suffix to an array element value.
 * Returns 1 if handled (out set), 0 if suffix not present, -1 if UNSUP. */
static int apply_arr_get_objfield_suffix(R*rt, const char *body, Val *elem, Val *out){
    char __objf[256];
    if(!arr_get_objfield_suffix(body,__objf,sizeof(__objf))) return 0;
    /* Apply: objh_unbox(__av) ? objh_field(__av,"field") : _ltng_str(__av?__av:"") */
    int is_obj = 0;
    Val *fv = NULL;
    if(elem->tag==V_OBJ && elem->o){ is_obj=1; fv=obj_get_ref(elem,__objf); }
    else if(elem->tag==V_STR && elem->s && elem->s[0]){
        /* pipe-encoded object string "k|v|k|v" */
        if(strncmp(elem->s,"__ltng_objh:",12)!=0 && strncmp(elem->s,"__ltng_obj:",11)!=0 && strchr(elem->s,'|')){
            Val ov; memset(&ov,0,sizeof(ov)); ov.tag=V_OBJ; ov.o=NULL;
            char *tmp2=Sdup(elem->s); if(tmp2){ char *save2=NULL; char *tk=strtok_r(tmp2,"|",&save2); char *lastk=NULL; while(tk){ if(!lastk){ lastk=Sdup(tk); } else { obj_set(&ov,lastk,Vstr(tk)); free(lastk); lastk=NULL; } tk=strtok_r(NULL,"|",&save2); } if(lastk){ obj_set(&ov,lastk,Vstr("")); free(lastk); } free(tmp2); }
            fv=obj_get_ref(&ov,__objf);
            if(fv){ *out=vcopy(fv); vfree(&ov); return 1; }
            vfree(&ov);
            /* not a real pipe-map object; fall through to string fallback */
        } else if(strncmp(elem->s,"__ltng_objh:",12)==0 || strncmp(elem->s,"__ltng_obj:",11)==0){
            /* opaque handle - cannot safely resolve without runtime table */
            rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported objh handle field read"); return -1;
        }
    }
    if(is_obj){ *out = fv?vcopy(fv):Vstr(""); return 1; }
    /* non-object: _ltng_str(__av?__av:"") */
    { char *s=vtos(elem);
      /* lossy V_OBJ stringification - cannot recover fields; fallback-safe */
      if(s && strcmp(s,"[object]")==0){ free(s); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported objh handle field read"); return -1; }
      *out=Vstr(s?s:""); free(s); return 1; }
}

static int pure_arr_get_body(const char *body){
    if(!body || count_substr(body,"_ltng_arr_get(")!=1) return 0;
    char _f[256];
    int objfield = arr_get_objfield_suffix(body, _f, sizeof(_f));
    const char *scan=body;
    while((scan=strstr(scan,"_ltng_"))!=NULL){
        /* Skip identifier names like __ltng_cur (underscore-prefixed temp). */
        if(scan > body && scan[-1]=='_'){ scan += 6; continue; }
        if(strncmp(scan,"_ltng_arr_get(",14)==0){ scan+=14; continue; }
        if(strncmp(scan,"_ltng_throw_value(",18)==0){ scan+=18; continue; }
        if(objfield && strncmp(scan,"_ltng_objh_unbox(",17)==0){ scan+=17; continue; }
        if(objfield && strncmp(scan,"_ltng_objh_field(",17)==0){ scan+=17; continue; }
        if(objfield && strncmp(scan,"_ltng_str(",10)==0){ scan+=10; continue; }
        return 0;
    }
    if(strstr(body,"__ltng_call_indirect")) return 0;
    return 1;
}

/* Pure chained jagged array index read (multiple _ltng_arr_get calls, no mutations). */
static int pure_jagged_read_body(const char *body){
    if(!body) return 0;
    if(!strstr(body,"int __i0 = (int)(") || !strstr(body,"const char *__av0 = _ltng_arr_get(") ||
       (!strstr(body,"_ltng_arena_push(__cur);") && !strstr(body,"__rlen;"))) return 0;
    if(strstr(body,"_ltng_arr_push") || strstr(body,"_ltng_arr_set") || strstr(body,"_ltng_arr_copy(") ||
       strstr(body,"_ltng_arr_slice(") || strstr(body,"_ltng_arr_sort") || strstr(body,"_ltng_arr_reverse") ||
       strstr(body,"_ltng_arr_insert") || strstr(body,"_ltng_arr_remove") || strstr(body,"_ltng_call_")) return 0;
    const char *scan=body;
    while((scan=strstr(scan,"_ltng_"))!=NULL){
        if(scan>body && scan[-1]=='_'){ scan+=6; continue; }
        if(strncmp(scan,"_ltng_arr_get(",14)==0){ scan+=14; continue; }
        if(strncmp(scan,"_ltng_throw_value(",18)==0){ scan+=18; continue; }
        if(strncmp(scan,"_ltng_ah_unbox(",15)==0){ scan+=15; continue; }
        if(strncmp(scan,"_ltng_ds_new(",13)==0){ scan+=13; continue; }
        if(strncmp(scan,"_ltng_ds_set(",13)==0){ scan+=13; continue; }
        if(strncmp(scan,"_ltng_arena_push(",17)==0){ scan+=17; continue; }
        if(strncmp(scan,"_ltng_ah ",9)==0){ scan+=9; continue; } /* C type name, not a call */
        if(strncmp(scan,"_ltng_objh ",11)==0){ scan+=11; continue; }
        if(strncmp(scan,"_ltng_ah_release(",17)==0){ scan+=17; continue; }
        if(strncmp(scan,"_ltng_objh_release(",19)==0){ scan+=19; continue; }
        if(strncmp(scan,"_ltng_objh_unbox(",17)==0){ scan+=17; continue; }
        if(strncmp(scan,"_ltng_ah *__lah=",16)==0){ scan+=16; continue; }
        return 0;
    }
    return 1;
}

/* Validate every stmt-expr body in an expression that contains array gets. */
static int arr_get_bodies_pure(const char *expr){
    const char *p=expr;
    while(p && (p=strstr(p,"({"))!=NULL){
        const char *q=p+2; int depth=1;
        while(*q && depth>0){
            if(*q=='"'){ q++; while(*q && *q!='"'){ if(*q=='\\'&&q[1]) q+=2; else q++; } if(*q=='"') q++; continue; }
            if(*q=='\''){ q++; if(*q=='\\'&&q[1]) q+=2; else if(*q) q++; if(*q=='\'') q++; continue; }
            if(*q=='{'){ depth++; q++; continue; }
            if(*q=='}'){ depth--; q++; if(depth==0) break; continue; }
            q++;
        }
        size_t n=(q>p+2)?(size_t)(q-(p+2)):0;
        if(n && n<32768){
            char *body=(char*)malloc(n+1);
            if(body){
                memcpy(body,p+2,n); body[n]=0;
                if(strstr(body,"_ltng_arr_get(") && !pure_arr_get_body(body) && !pure_jagged_read_body(body)){ free(body); return 0; }
                free(body);
            }
        }
        p=q;
    }
    return 1;
}

/* Evaluate a lowered _ltng_ds_fmt / _ltng_ds_new value assigned to VAR in body. */
static int eval_lowered_fmt_var(R*rt, Env*e, const char *body, const char *var, Val *out){
    const char *p=body;
    while((p=strstr(p,var))!=NULL){
        const char *eq=ws(p+strlen(var));
        if(*eq!='='){ p+=strlen(var); continue; }
        const char *q=ws(eq+1);
        const char *fmt=strstr(q,"_ltng_ds_fmt(");
        const char *ds=strstr(q,"_ltng_ds_new(");
        const char *src=NULL;
        if(fmt && (!ds || fmt<ds)) src=fmt+strlen("_ltng_ds_fmt(");
        else if(ds) src=ds+strlen("_ltng_ds_new(");
        if(src && src-q<32){
            const char *fq=strchr(src,'"');
            if(fq && fq<src+8){
                fq++; char fmtb[32]={0}; size_t fi=0;
                while(*fq && *fq!='"' && fi+1<sizeof(fmtb)) fmtb[fi++]=*fq++;
                if(*fq=='"'){
                    fq++; while(*fq && *fq!=',') fq++; if(*fq==',') fq++;
                    fq=ws(fq);
                    if(strncmp(fq,"(long long)",11)==0) fq=ws(fq+11);
                    else if(strncmp(fq,"(double)",8)==0) fq=ws(fq+8);
                    else if(strncmp(fq,"(int)",5)==0) fq=ws(fq+5);
                    const char *ep=fq; Val tv=eval_expr_p(rt,e,&ep);
                    if(rt->flow==FL_NONE){
                        if(strstr(fmtb,"%lld")||strstr(fmtb,"%ld")||strstr(fmtb,"%d")) *out=Vint(vtoi(&tv));
                        else if(strstr(fmtb,"%g")||strstr(fmtb,"%f")) *out=Vfloat(vton(&tv));
                        else { char *ss=vtos(&tv); *out=Vstr(ss?ss:""); free(ss); }
                        vfree(&tv); return 1;
                    }
                    vfree(&tv); rt->flow=FL_NONE; rt->err[0]=0;
                }
            } else {
                const char *ep=src; Val tv=eval_expr_p(rt,e,&ep);
                if(rt->flow==FL_NONE && (*ep=='"' || *ep==')')){
                    *out=tv; return 1;
                }
                vfree(&tv); rt->flow=FL_NONE; rt->err[0]=0;
            }
        }
        p=eq+1;
    }
    return 0;
}

/* Resolve the base array + 0-based index of a single-level indexed nested array
 * read: ({ int __i0 = (int)(I); ... __i0 + (ROOT__ah->len); ... }) */
static int eval_indexed_nested_elem(R*rt, Env*e, const char *body, Val *out){
    if(!body) return 0;
    const char *ip=strstr(body,"int __i0 = (int)(");
    const char *ap=strstr(body,"__i0 + (");
    if(!ip || !ap) return 0;
    ap += strlen("__i0 + (");
    char rname[256]={0}; size_t ri=0;
    while((isalnum((unsigned char)ap[ri])||ap[ri]=='_') && ri+1<sizeof(rname)){ rname[ri]=ap[ri]; ri++; } rname[ri]=0;
    char *sfx=strstr(rname,"__ah"); if(sfx) *sfx=0;
    Bind *rb=rname[0]?env_find(e,rname):NULL;
    if(!rb || (rb->v.tag!=V_ARR && rb->v.tag!=V_STR)) return 0;
    Val root=vcopy(&rb->v);
    if(root.tag==V_STR) varr_ensure_pipe(&root);
    if(root.tag!=V_ARR || !root.a){ vfree(&root); return 0; }
    ip += strlen("int __i0 = (int)(");
    int d=1; const char *q=ip;
    while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
    char ibuf[256]; size_t il=(size_t)(q-ip);
    int ok=0;
    if(il>0 && il<sizeof(ibuf)){
        memcpy(ibuf,ip,il); ibuf[il]=0;
        const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
        if(rt->flow==FL_NONE && *ws(ep)==0){
            long long idx=vtoi(&iv); vfree(&iv);
            long long i0 = idx>0?idx-1:(long long)root.a->n+idx;
            if(idx!=0 && i0>=0 && i0<root.a->n){
                Val el=vcopy(&root.a->v[i0]);
                if(el.tag==V_STR) varr_ensure_pipe(&el);
                *out=el; ok=1;
            }
        } else { vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0; }
    }
    vfree(&root);
    return ok;
}

/* Evaluate a value-consumed UFCS / call-result array chain in a lowered GNU
 * statement expression:
 *   LtngValue *__td=NULL; int __tl=0; int __tc=0;
 *   _ltng_arr_copy(SRC, &__td, &__tl, &__tc, ...);
 *   <whitelisted ops on __td/__tl/__tc>
 *   char *__fres = (char *)(RESULT); ... _ltng_arena_push_once(__fres);
 * The copy is independent of the source V_ARR, so mutating ops on the temp
 * cannot affect the original. Returns 1 with *out set; 0 if not exact. */
static int eval_copy_chain(R*rt, Env*e, const char *body, Val *out){
    if(!body) return 0;
    const char *cp=strstr(body,"_ltng_arr_copy(");
    const char *fres=strstr(body,"__fres");
    if(!cp || !fres) return 0;
    if(strstr(body,"_ltng_call_") || strstr(body,"_ltng_objh_") || strstr(body,"_ltng_add_") ||
       strstr(body,"_ltng_try_") || strstr(body,"_ltng_throw_value(\"Error\",\"Array index 0")) return 0;
    /* Extract temp names from `LtngValue *__td=NULL; int __tl=0[,] [int] __tc=0`. */
    char t[64]={0}, l[64]={0}, c[64]={0};
    const char *decl=strstr(body,"LtngValue *");
    if(decl){
        const char *p=ws(decl+strlen("LtngValue *"));
        size_t n=0; while((isalnum((unsigned char)p[n])||p[n]=='_') && n+1<sizeof(t)){ t[n]=p[n]; n++; } t[n]=0;
        const char *li=strstr(decl,"int ");
        if(li && li<cp){
            p=ws(li+4); n=0; while((isalnum((unsigned char)p[n])||p[n]=='_') && n+1<sizeof(l)){ l[n]=p[n]; n++; } l[n]=0;
            const char *after_l = p+n;
            const char *comma = strchr(after_l, ',');
            const char *semi = strchr(after_l, ';');
            if(comma && (!semi || comma < semi)){
                p=ws(comma+1); n=0; while((isalnum((unsigned char)p[n])||p[n]=='_') && n+1<sizeof(c)){ c[n]=p[n]; n++; } c[n]=0;
            } else {
                const char *ci=strstr(li+4,"int ");
                if(ci && ci<cp){
                    p=ws(ci+4); n=0; while((isalnum((unsigned char)p[n])||p[n]=='_') && n+1<sizeof(c)){ c[n]=p[n]; n++; } c[n]=0;
                }
            }
        }
    }
    if(!t[0] || !l[0] || strlen(t)>32 || strlen(l)>32 || strlen(c)>32) return 0;

    /* Resolve source: bound array var or direct lowered call inside _ltng_v_ah(...). */
    Val src=Vnull();
    const char *arg=ws(cp+strlen("_ltng_arr_copy("));
    char rname[256]={0}; size_t rn=0;
    while((isalnum((unsigned char)arg[rn])||arg[rn]=='_') && rn+1<sizeof(rname)){ rname[rn]=arg[rn]; rn++; } rname[rn]=0;
    char *sfx=strstr(rname,"__ah"); if(sfx) *sfx=0;
    if(rname[0]){
        Bind *rb=env_find(e,rname);
        if(!rb) return 0;
        src=vcopy(&rb->v);
        if(src.tag==V_STR) varr_ensure_pipe(&src);
    } else {
        const char *vah=strstr(body,"_ltng_v_ah(");
        if(!vah) return 0;
        const char *ip=ws(vah+strlen("_ltng_v_ah("));
        int d=1; const char *q=ip;
        while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
        if(d!=0 || q-ip>=4096) return 0;
        char ibuf[4096]; size_t il=(size_t)(q-ip);
        memcpy(ibuf,ip,il); ibuf[il]=0;
        if(!is_direct_lowered_call(ibuf)) return 0;
        src=try_eval_lowered_call(rt,e,ibuf);
        if(rt->flow!=FL_NONE){
            if(rt->flow==FL_ERR) return 0;
            vfree(&src); rt->flow=FL_NONE; rt->err[0]=0;
            return 0;
        }
        if(src.tag==V_STR) varr_ensure_pipe(&src);
    }
    if(src.tag!=V_ARR || !src.a){ vfree(&src); return 0; }
    Val tmp=Varr();
    for(int i=0;i<src.a->n;i++) varr_push(&tmp, vcopy(&src.a->v[i]));
    vfree(&src);

    /* Whitelist every _ltng_* helper used in the body. */
    const char *scan=body;
    while((scan=strstr(scan,"_ltng_"))!=NULL){
        if(scan>body && scan[-1]=='_'){ scan+=6; continue; }
        static const char *ok[]={
            "_ltng_arr_copy(","_ltng_arr_sort(","_ltng_arr_reverse(","_ltng_arr_push(","_ltng_arr_pop_index(",
            "_ltng_arr_pop(","_ltng_arr_insert(","_ltng_arr_contains(","_ltng_arr_indexof(","_ltng_arr_slice(",
            "_ltng_arr_release_v(","_ltng_ds_fmt(","_ltng_ds_new(","_ltng_retbuf_fmt(","_ltng_arena_push_once(",
            "_ltng_ah_pack(","_ltng_ds_append(","_ltng_v_cstr(","_ltng_ah_box(","_ltng_v_ah(","_ltng_ah_unpack(",
            "_ltng_ah_free(","_ltng_ah_unbox(","_ltng_throw_value(","_ltng_v_null(","_ltng_ah "
        };
        int good=0;
        for(size_t k=0;k<sizeof(ok)/sizeof(ok[0]);k++){
            if(strncmp(scan,ok[k],strlen(ok[k]))==0){ scan+=strlen(ok[k]); good=1; break; }
        }
        if(!good){ vfree(&tmp); return 0; }
    }

    /* Helper to extract `(int)(EXPR)` at a marker. */
    Val ret=Vnull(); int gotret=0;
    const char *pos=body;
    for(int step=0;step<12;step++){
        char key[256];
        snprintf(key,sizeof(key),"_ltng_arr_sort(%s,%s)",t,l);
        const char *m=strstr(pos,key);
        if(m && (!strstr(pos,"_ltng_arr_reverse") || strstr(pos,key)<strstr(pos,"_ltng_arr_reverse"))){
            for(int i=1;i<tmp.a->n;i++){
                Val k=vcopy(&tmp.a->v[i]); int j=i-1;
                while(j>=0 && interp_val_numcmp(&tmp.a->v[j],&k)>0){ tmp.a->v[j+1]=tmp.a->v[j]; j--; }
                tmp.a->v[j+1]=k;
            }
            pos=m+strlen(key); continue;
        }
        snprintf(key,sizeof(key),"_ltng_arr_reverse(%s,%s)",t,l);
        m=strstr(pos,key);
        if(m && (!strstr(pos,"_ltng_arr_sort") || strstr(pos,key)<strstr(pos,"_ltng_arr_sort"))){
            for(int i=0,j=tmp.a->n-1;i<j;i++,j--){ Val x=tmp.a->v[i]; tmp.a->v[i]=tmp.a->v[j]; tmp.a->v[j]=x; }
            pos=m+strlen(key); continue;
        }
        /* Push / insert value from a lowered temp variable. */
        if(c[0]){ snprintf(key,sizeof(key),"_ltng_arr_push(&%s,&%s,&%s,",t,l,c); m=strstr(pos,key); }
        else m=NULL;
        if(!m){ snprintf(key,sizeof(key),"_ltng_arr_push(&%s,&%s,",t,l); m=strstr(pos,key); }
        if(m){
            const char *vp=ws(m+strlen(key));
            char vv[64]={0}; size_t vi=0;
            while((isalnum((unsigned char)vp[vi])||vp[vi]=='_') && vi+1<sizeof(vv)){ vv[vi]=vp[vi]; vi++; } vv[vi]=0;
            Val val=Vnull();
            if(vv[0] && eval_lowered_fmt_var(rt,e,body,vv,&val)){
                varr_push(&tmp,val);
                char *sv=vtos(&val); ret=Vstr(sv?sv:""); free(sv); gotret=1;
                vfree(&val); pos=m+strlen(key); continue;
            }
            vfree(&val); vfree(&tmp); return 0;
        }
        snprintf(key,sizeof(key),"_ltng_arr_pop_index(%s, &%s, (int)(",t,l);
        m=strstr(pos,key);
        if(!m){ snprintf(key,sizeof(key),"_ltng_arr_pop_index(%s,&%s,(int)(",t,l); m=strstr(pos,key); }
        if(m){
            const char *ip=m+strlen(key); int d=1; const char *q=ip;
            while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
            char ibuf[128]; size_t il=(size_t)(q-ip); if(il>=sizeof(ibuf)){ vfree(&tmp); return 0; }
            memcpy(ibuf,ip,il); ibuf[il]=0;
            const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
            if(rt->flow!=FL_NONE || *ws(ep)!=0){ vfree(&iv); vfree(&tmp); rt->flow=FL_NONE; rt->err[0]=0; return 0; }
            long long idx=vtoi(&iv); vfree(&iv);
            long long i0=idx>0?idx-1:(long long)tmp.a->n+idx;
            if(idx!=0 && i0>=0 && i0<tmp.a->n){
                ret=vcopy(&tmp.a->v[i0]);
                vfree(&tmp.a->v[i0]);
                memmove(&tmp.a->v[i0],&tmp.a->v[i0+1],(size_t)(tmp.a->n-i0-1)*sizeof(Val));
                tmp.a->n--;
            } else ret=Vstr("");
            gotret=1; pos=q; continue;
        }
        snprintf(key,sizeof(key),"_ltng_arr_pop(%s, &%s)",t,l);
        m=strstr(pos,key);
        if(!m){ snprintf(key,sizeof(key),"_ltng_arr_pop(%s,&%s)",t,l); m=strstr(pos,key); }
        if(m){
            if(tmp.a->n>0){ tmp.a->n--; ret=vcopy(&tmp.a->v[tmp.a->n]); vfree(&tmp.a->v[tmp.a->n]); }
            else ret=Vstr("");
            gotret=1; pos=m+strlen(key); continue;
        }
        if(c[0]){ snprintf(key,sizeof(key),"_ltng_arr_insert(&%s,&%s,&%s,(int)(",t,l,c); m=strstr(pos,key); }
        else m=NULL;
        if(!m){ snprintf(key,sizeof(key),"_ltng_arr_insert(&%s,&%s,(int)(",t,l); m=strstr(pos,key); }
        if(m){
            const char *ip=m+strlen(key); int d=1; const char *q=ip;
            while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
            char ibuf[128]; size_t il=(size_t)(q-ip); if(il>=sizeof(ibuf)){ vfree(&tmp); return 0; }
            memcpy(ibuf,ip,il); ibuf[il]=0;
            const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
            if(rt->flow!=FL_NONE || *ws(ep)!=0){ vfree(&iv); vfree(&tmp); rt->flow=FL_NONE; rt->err[0]=0; return 0; }
            long long idx=vtoi(&iv); vfree(&iv);
            const char *vp=strchr(q,','); vp=vp?ws(vp+1):NULL;
            char vv[64]={0}; size_t vi=0;
            if(vp){
                while((isalnum((unsigned char)vp[vi])||vp[vi]=='_') && vi+1<sizeof(vv)){ vv[vi]=vp[vi]; vi++; }
            }
            vv[vi]=0;
            Val val=Vnull();
            if(!vv[0] || !eval_lowered_fmt_var(rt,e,body,vv,&val)){ vfree(&val); vfree(&tmp); return 0; }
            long long i0=idx>0?idx-1:(long long)tmp.a->n+idx;
            if(i0<0) i0=0;
            if(i0>tmp.a->n) i0=tmp.a->n;
            if(tmp.a->n>=tmp.a->cap){ int nc=tmp.a->cap?tmp.a->cap*2:8; Val*nv=(Val*)realloc(tmp.a->v,nc*sizeof(Val)); if(!nv){ vfree(&val); vfree(&tmp); return 0; } tmp.a->v=nv; tmp.a->cap=nc; }
            memmove(&tmp.a->v[i0+1],&tmp.a->v[i0],(size_t)(tmp.a->n-i0)*sizeof(Val));
            tmp.a->v[i0]=val; tmp.a->n++;
            char *sv=vtos(&val); ret=Vstr(sv?sv:""); free(sv); gotret=1;
            pos=q; continue;
        }
        snprintf(key,sizeof(key),"_ltng_arr_contains(%s,%s,",t,l);
        m=strstr(pos,key);
        if(m){
            const char *vp=ws(m+strlen(key));
            char vv[64]={0}; size_t vi=0;
            while((isalnum((unsigned char)vp[vi])||vp[vi]=='_') && vi+1<sizeof(vv)){ vv[vi]=vp[vi]; vi++; } vv[vi]=0;
            Val needle=Vnull();
            if(!vv[0] || !eval_lowered_fmt_var(rt,e,body,vv,&needle)){ vfree(&needle); vfree(&tmp); return 0; }
            char *cs=vtos(&needle); vfree(&needle);
            int found=0;
            for(int k=0;k<tmp.a->n;k++){ char *es=vtos(&tmp.a->v[k]); if(es && cs && strcmp(es,cs)==0){ found=1; free(es); break; } free(es); }
            free(cs); ret=Vstr(found?"true":"false"); gotret=1; pos=m+strlen(key); continue;
        }
        snprintf(key,sizeof(key),"_ltng_arr_indexof(%s,%s,",t,l);
        m=strstr(pos,key);
        if(m){
            const char *vp=ws(m+strlen(key));
            char vv[64]={0}; size_t vi=0;
            while((isalnum((unsigned char)vp[vi])||vp[vi]=='_') && vi+1<sizeof(vv)){ vv[vi]=vp[vi]; vi++; } vv[vi]=0;
            Val needle=Vnull();
            if(!vv[0] || !eval_lowered_fmt_var(rt,e,body,vv,&needle)){ vfree(&needle); vfree(&tmp); return 0; }
            char *cs=vtos(&needle); vfree(&needle);
            long long found=0;
            for(int k=0;k<tmp.a->n;k++){ char *es=vtos(&tmp.a->v[k]); if(es && cs && strcmp(es,cs)==0){ found=k+1; free(es); break; } free(es); }
            free(cs); ret=Vint(found); gotret=1; pos=m+strlen(key); continue;
        }
        snprintf(key,sizeof(key),"_ltng_arr_slice(%s,%s,(int)(",t,l);
        m=strstr(pos,key);
        if(m){
            const char *ip=m+strlen(key);
            long long vals[2];
            for(int k=0;k<2;k++){
                int d=1; const char *q=ip;
                while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
                char ibuf[128]; size_t il=(size_t)(q-ip); if(il>=sizeof(ibuf)){ vfree(&tmp); return 0; }
                memcpy(ibuf,ip,il); ibuf[il]=0;
                const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
                if(rt->flow!=FL_NONE || *ws(ep)!=0){ vfree(&iv); vfree(&tmp); rt->flow=FL_NONE; rt->err[0]=0; return 0; }
                vals[k]=vtoi(&iv); vfree(&iv);
                ip=ws(q); if(*ip==',') ip=ws(ip+1);
            }
            long long start=vals[0], end=vals[1];
            if(start==0 || end==0){ vfree(&tmp); rt_throw(rt,"Error","Array index 0 is invalid (1-based indexing)",0,0); return 0; }
            if(start>0) start--; else start+=(long long)tmp.a->n;
            if(end>0) end--; else end+=(long long)tmp.a->n;
            if(start<0) start=0;
            if(end<0) end=0;
            if(start>tmp.a->n) start=tmp.a->n;
            if(end>tmp.a->n) end=tmp.a->n;
            if(start>end) start=end;
            Val sliced=Varr();
            for(long long k=start;k<end;k++) varr_push(&sliced, vcopy(&tmp.a->v[k]));
            vfree(&tmp); tmp=sliced; pos=m+strlen(key); continue;
        }
        break;
    }

    /* Result production. */
    char packkey[256]; snprintf(packkey,sizeof(packkey),"_ltng_ah_pack(%s,%s,%s)",t,l,c);
    if(gotret && strstr(body,packkey)){
        /* __fres is the packed array, not the popped/pushed scalar. */
        Val cp=Varr();
        for(int k=0;k<tmp.a->n;k++) varr_push(&cp, vcopy(&tmp.a->v[k]));
        vfree(&tmp); vfree(&ret); *out=cp; return 1;
    }
    if(!gotret){
        if(strstr(body,"_ltng_ah_pack(") && strstr(body,packkey)){
            Val cp=Varr();
            for(int k=0;k<tmp.a->n;k++) varr_push(&cp, vcopy(&tmp.a->v[k]));
            vfree(&tmp); *out=cp; return 1;
        }
        const char *rib=strstr(body,"_ltng_retbuf_fmt(\"true\")");
        if(rib && (strstr(body,"_ltng_arr_sort(") || strstr(body,"_ltng_arr_reverse("))){ vfree(&tmp); *out=Vstr("true"); return 1; }
        const char *ri=strstr(body,"_ltng_retbuf_fmt(\"%d\",");
        if(ri){
            const char *vp=ws(ri+strlen("_ltng_retbuf_fmt(\"%d\","));
            char vv[64]={0}; size_t vi=0;
            while((isalnum((unsigned char)vp[vi])||vp[vi]=='_') && vi+1<sizeof(vv)){ vv[vi]=vp[vi]; vi++; } vv[vi]=0;
            Val nv=Vnull();
            if(vv[0] && eval_lowered_fmt_var(rt,e,body,vv,&nv)){ vfree(&tmp); *out=nv; return 1; }
            vfree(&nv); vfree(&tmp); return 0;
        }
        const char *rs=strstr(body,"_ltng_retbuf_fmt(\"%s\",_ltng_v_cstr(");
        if(rs && strstr(body,"__tl")){
            const char *nm=strstr(body,"[__tl");
            (void)nm;
            if(tmp.a->n>0){
                char *sv=vtos(&tmp.a->v[tmp.a->n-1]); vfree(&tmp); *out=Vstr(sv?sv:""); free(sv); return 1;
            }
            vfree(&tmp); *out=Vstr(""); return 1;
        }
        /* Indexed element read from temp: ({ int __i=(int)(I); ... ?_ltng_ds_new(_ltng_v_cstr(T[I])):... }) */
        const char *idxkey=strstr(body,"int __i=(int)(");
        if(idxkey && strstr(body,"_ltng_v_cstr(") && strstr(body,"_ltng_ds_new(\"\");")){
            const char *ip=idxkey+strlen("int __i=(int)(");
            int d=1; const char *q=ip;
            while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
            char ibuf[128]; size_t il=(size_t)(q-ip); if(il>=sizeof(ibuf)){ vfree(&tmp); return 0; }
            memcpy(ibuf,ip,il); ibuf[il]=0;
            const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
            if(rt->flow!=FL_NONE || *ws(ep)!=0){ vfree(&iv); vfree(&tmp); rt->flow=FL_NONE; rt->err[0]=0; return 0; }
            long long idx=vtoi(&iv); vfree(&iv);
            long long i0=idx>0?idx-1:(long long)tmp.a->n+idx;
            if(idx!=0 && i0>=0 && i0<tmp.a->n){ *out=vcopy(&tmp.a->v[i0]); vfree(&tmp); return 1; }
            vfree(&tmp); *out=Vstr(""); return 1;
        }
        vfree(&tmp); return 0;
    }
    /* _ltng_retbuf_fmt("%s",__cr?"true":"false") -> native prints bool string via vtos(V_BOOL). */
    vfree(&tmp); *out=ret; return 1;
}

/* Interpret narrow, pure lowered GNU statement expressions used as values.
 * Anything not positively recognized returns 0 so existing paths (or the
 * fallback compile) decide semantics. */

/* Evaluate a lowered array-to-string join stmt-expr:
 * ({ _ltng_ah *__ah=_ltng_ah_unbox(_ltng_ah_pack(VAR__ah->d,...)); char *__r=_ltng_ds_new("");
 *    if(__ah){ for(int _i=0;_i<__ah->len;_i++){ if(_i) _ltng_ds_append(&__r,", "); _ltng_ds_append(&__r,_ltng_v_cstr(__ah->d[_i])); } ... }
 *    _ltng_arena_push(__r); })
 * Also supports call-result source: _ltng_v_ah(fn(_ltng_v_null(), L, C)) */
static int eval_arr_join_stmt(R*rt, Env*e, const char *body, Val *outv){
    if(!body) return 0;
    if(!strstr(body,"_ltng_ds_new(\"\\0\")") && !strstr(body,"_ltng_ds_new(\"\")")) return 0;
    if(!strstr(body,"_ltng_ds_append(&__r,\", \")") ||
       !strstr(body,"_ltng_ds_append(&__r,_ltng_v_cstr(__ah->d[_i]))") ||
       !strstr(body,"_ltng_arena_push(__r)")) return 0;
    if(!strstr(body,"__ah->len")) return 0;
    /* disallow mutating ops / unknown side effects */
    if(strstr(body,"_ltng_arr_push")||strstr(body,"_ltng_arr_pop")||strstr(body,"_ltng_arr_set")||
       strstr(body,"_ltng_arr_remove")||strstr(body,"_ltng_arr_insert")||strstr(body,"_ltng_arr_sort")||
       strstr(body,"_ltng_arr_reverse")) return 0;
    Val arr=Vnull(); int got=0;
    /* Var-pack source: _ltng_ah_unbox(_ltng_ah_pack(NAME__ah->d, ...)). */
    const char *pack = strstr(body,"_ltng_ah_pack(");
    if(pack){
        const char *pk = pack + strlen("_ltng_ah_pack(");
        pk=ws(pk);
        const char *id0=pk; while(isalnum((unsigned char)*pk)||*pk=='_') pk++;
        char aname[256]={0}; size_t an=(size_t)(pk-id0); if(an<sizeof(aname)){ memcpy(aname,id0,an); aname[an]=0; }
        char *sfx=strstr(aname,"__ah"); if(sfx) *sfx=0;
        if(aname[0] && strncmp(pk,"->d",3)==0){
            Bind *b=env_find(e,aname);
            if(b && b->v.tag==V_ARR && b->v.a){ arr=vcopy(&b->v); got=1; }
        }
    }
    if(!got){
        const char *vah = strstr(body,"_ltng_v_ah(");
        if(vah){
            const char *pp = vah + strlen("_ltng_v_ah(");
            pp=ws(pp);
            char fnm[256]={0}; size_t fi=0; while(pp[fi] && (isalnum((unsigned char)pp[fi])||pp[fi]=='_') && fi+1<sizeof(fnm)){ fnm[fi]=pp[fi]; fi++; } fnm[fi]=0;
            if(fnm[0] && pp[fi]=='('){
                const char *args = pp+fi+1;
                if(strncmp(args,"_ltng_v_null()",14)==0){
                    const char *q2=ws(args+14);
                    int ok=0;
                    if(*q2==','){ q2=ws(q2+1); while(*q2=='-'||isdigit((unsigned char)*q2)) q2++; q2=ws(q2); if(*q2==','){ q2=ws(q2+1); while(*q2=='-'||isdigit((unsigned char)*q2)) q2++; q2=ws(q2);} if(*q2==')') ok=1; }
                    else if(*q2==')') ok=1;
                    if(ok){
                        Val r = call_fn_by_name(rt,e,fnm,0,NULL);
                        if(rt->flow==FL_NONE && r.tag==V_ARR){ arr=r; got=1; }
                        else { vfree(&r); if(rt->flow==FL_ERR) return -1; rt->flow=FL_NONE; rt->err[0]=0; }
                    }
                }
            }
        }
    }
    if(!got) return 0;
    size_t cap=64; char *buf=(char*)malloc(cap); if(!buf){ vfree(&arr); return 0; }
    size_t len=0; buf[0]=0;
    int n = arr.a?arr.a->n:0;
    for(int i=0;i<n;i++){
        if(i>0){ const char *sep=", "; size_t sl=2; if(len+sl+1>=cap){ size_t nc=(cap+sl+1)*2; char*nb=(char*)realloc(buf,nc); if(!nb){free(buf); vfree(&arr); return 0;} buf=nb; cap=nc; } memcpy(buf+len,sep,sl); len+=sl; buf[len]=0; }
        char *sv=vtos(&arr.a->v[i]); const char *ss=sv?sv:""; size_t sl=strlen(ss);
        if(len+sl+1>=cap){ size_t nc=(len+sl+1)*2; char*nb=(char*)realloc(buf,nc); if(!nb){free(sv);free(buf); vfree(&arr); return 0;} buf=nb; cap=nc; }
        memcpy(buf+len,ss,sl); len+=sl; buf[len]=0; free(sv);
    }
    vfree(&arr);
    *outv = Vstr(buf);
    free(buf);
    return 1;
}
static int interp_obj_key_index(const char *s, long long n, long long *out_i){
    if(!s) return 0;
    char *end=NULL;
    double d = strtod(s, &end);
    if(end == s) return 0;
    if(*end != '\0') return 0;
    if(d > 1e15 || d < -1e15) return 0;
    long long i = (long long)d;
    if(i > 0) i = i - 1;
    else if(i < 0) i = n + i;
    else i = -1;
    if(out_i) *out_i = i;
    return 1;
}

static void interp_strip_const_char_cast(const char **p){
    if(!p || !*p) return;
    const char *s = ws(*p);
    if(strncmp(s, "(const char*)", 13) == 0){
        s = ws(s + 13);
        *p = s;
    }
}

/* #4 computed bracket read on schema-known object: stmt-expr body with ltngobj marker.
 * Reads current flattened field <ROOT>__<mangled KEY> from env so dot/bracket sets stay coherent. */
static int eval_obj_key_snapshot_body(R*rt, Env*e, const char *body, Val *outv){
    if(!body || !outv) return 0;
    const char *c = strstr(body, "/*ltngobj:");
    if(!c) return 0;

    /* Unified ambiguous object/array computed-key read (4B). */
    if(strstr(c, "__okk=") && strstr(c, "_ltng_objh_unbox(")){
        const char *ub = strstr(c, "_ltng_objh_unbox(");
        const char *np = ub + strlen("_ltng_objh_unbox(");
        while(*np==' '||*np=='\t') np++;
        const char *n0=np; while(isalnum((unsigned char)*np)||*np=='_') np++;
        char name[256]; size_t nl=(size_t)(np-n0);
        if(nl>0 && nl<sizeof(name)){
            memcpy(name,n0,nl); name[nl]=0;
            /* extract key source (preferred) */
            char *ksrc = NULL;
            const char *ksm = strstr(c, "/*ltngksrc:");
            if(ksm){
                const char *ks0 = ksm + strlen("/*ltngksrc:");
                const char *ks1 = strstr(ks0, "*/");
                if(ks1 && ks1 >= ks0){
                    size_t ksl = (size_t)(ks1-ks0);
                    ksrc = (char*)malloc(ksl+1);
                    if(ksrc){ memcpy(ksrc, ks0, ksl); ksrc[ksl]=0; }
                }
            }
            /* extract key C expr from __okk = (...) */
            char *kexpr = NULL;
            const char *kk = strstr(c, "__okk=");
            if(kk){
                const char *kp = kk + strlen("__okk=");
                kp = ws(kp);
                if(*kp == '('){
                    int d2=0,inq2=0; char qc2=0; const char *q2=kp;
                    while(*q2){
                        if(inq2){ if(*q2=='\\' && q2[1]){ q2+=2; continue; } if(*q2==qc2) inq2=0; q2++; continue; }
                        if(*q2=='"'||*q2=='\''){ inq2=1; qc2=*q2; q2++; continue; }
                        if(*q2=='(') d2++;
                        else if(*q2==')'){ d2--; if(d2==0){ q2++; break; } }
                        q2++;
                    }
                    if(d2==0 && q2 > kp+1){
                        size_t kl2 = (size_t)((q2-1) - (kp+1));
                        kexpr = (char*)malloc(kl2+1);
                        if(kexpr){ memcpy(kexpr, kp+1, kl2); kexpr[kl2]=0; }
                    }
                }
            }
            /* evaluate key */
            Val kv = Vnull();
            int got_key = 0;
            if(ksrc){
                /* manual trim */
                const char *tb=ksrc; while(*tb && isspace((unsigned char)*tb)) tb++;
                size_t tlen=strlen(tb); while(tlen>0 && isspace((unsigned char)tb[tlen-1])) tlen--;
                char *ksrc2 = (char*)malloc(tlen+1);
                if(ksrc2){ memcpy(ksrc2,tb,tlen); ksrc2[tlen]=0; }
                if(ksrc2 && ksrc2[0]){
                    int bare = (isalpha((unsigned char)ksrc2[0])||ksrc2[0]=='_');
                    for(char *pp=ksrc2; bare && *pp; pp++){ if(!(isalnum((unsigned char)*pp)||*pp=='_')) bare=0; }
                    if(bare){
                        Bind *kb = env_find(e, ksrc2);
                        if(kb){ kv = vcopy(&kb->v); got_key = 1; }
                        else { /* unbound bare ident - do not accept */ got_key = 0; }
                    } else {
                        const char *ep = ksrc2;
                        kv = eval_expr_p(rt,e,&ep);
                        ep = ws(ep);
                        if(rt->flow==FL_NONE && *ep==0) got_key = 1;
                        else { vfree(&kv); kv=Vnull(); if(rt->flow!=FL_ERR){ rt->flow=FL_NONE; rt->err[0]=0; } got_key = 0; }
                    }
                }
                free(ksrc2);
            }
            if(!got_key && kexpr){
                const char *ke2 = kexpr;
                interp_strip_const_char_cast(&ke2);
                /* also trim */
                const char *tb=ke2; while(*tb && isspace((unsigned char)*tb)) tb++;
                int bare = 0;
                if(isalpha((unsigned char)tb[0])||tb[0]=='_'){
                    bare=1; const char *pp=tb; while(*pp && (isalnum((unsigned char)*pp)||*pp=='_')) pp++; if(*ws(pp)!=0) bare=0;
                }
                if(bare){
                    char bid[256]; size_t bl=0; while(tb[bl] && (isalnum((unsigned char)tb[bl])||tb[bl]=='_') && bl+1<sizeof(bid)) { bid[bl]=tb[bl]; bl++; } bid[bl]=0;
                    Bind *kb = env_find(e,bid);
                    if(kb){ kv=vcopy(&kb->v); got_key=1; }
                }
                if(!got_key){
                    const char *ep = ke2;
                    kv = eval_expr_p(rt,e,&ep);
                    ep = ws(ep);
                    if(rt->flow==FL_NONE && *ep==0) got_key = 1;
                    else { vfree(&kv); kv=Vnull(); if(rt->flow!=FL_ERR){ rt->flow=FL_NONE; rt->err[0]=0; } got_key = 0; }
                }
            }
            free(ksrc);
            free(kexpr);
            if(!got_key){ vfree(&kv); return 0; }
            char *ks = vtos(&kv);
            vfree(&kv);
            if(!ks) ks = Sdup("");
            Bind *rb2 = env_find(e, name);
            if(rb2 && rb2->v.tag==V_OBJ){
                Val *rf = obj_get_ref(&rb2->v, ks);
                if(rf){
                    if(rf->tag==V_OBJ || rf->tag==V_ARR) *outv = vcopy(rf);
                    else { char *ss=vtos(rf); *outv=Vstr(ss?ss:""); free(ss); }
                } else *outv=Vstr("");
                free(ks); return 1;
            }
            if(rb2 && rb2->v.tag==V_ARR){
                long long n = rb2->v.a ? rb2->v.a->n : 0;
                long long idx = 0;
                if(interp_obj_key_index(ks, n, &idx) && idx>=0 && idx<n){
                    Val *el = &rb2->v.a->v[idx];
                    if(el->tag==V_OBJ || el->tag==V_ARR) *outv = vcopy(el);
                    else { char *ss=vtos(el); *outv=Vstr(ss?ss:""); free(ss); }
                } else {
                    *outv=Vstr("");
                }
                free(ks); return 1;
            }
            {
                char *fv2=obj_resolve_field_alloc(name,ks);
                Bind *fb2=fv2?env_find(e,fv2):NULL; free(fv2);
                if(fb2){ char *ss=vtos(&fb2->v); *outv=Vstr(ss?ss:""); free(ss); free(ks); return 1; }
                if(obj_lookup(name)){ *outv=Vstr(""); free(ks); return 1; }
            }
            free(ks);
            return 0;
        }
    }

    /* Ambiguous dispatch form: ({ / *ltngobj:* / _ltng_objh *__oh=_ltng_objh_unbox(NAME); __oh ? _ltng_objh_field(NAME, KEY) : ... }) */
    {
        const char *ub = strstr(c, "_ltng_objh_unbox(");
        const char *qf = strstr(c, "_ltng_objh_field(");
        if (ub && qf && strstr(c, "__oh ?")) {
            const char *np = ub + strlen("_ltng_objh_unbox(");
            while(*np==' '||*np=='\t') np++;
            const char *n0=np; while(isalnum((unsigned char)*np)||*np=='_') np++;
            char name[256]; size_t nl=(size_t)(np-n0);
            if(nl>0 && nl<sizeof(name)){
                memcpy(name,n0,nl); name[nl]=0;
                const char *fp = qf + strlen("_ltng_objh_field(");
                while(*fp==' '||*fp=='\t') fp++;
                while(isalnum((unsigned char)*fp)||*fp=='_') fp++; /* skip obj arg */
                while(*fp==' '||*fp=='\t') fp++;
                if(*fp==','){
                    fp++;
                    const char *kp2=fp;
                    int d2=0,inq2=0; char qc2=0; const char *q2=kp2;
                    while(*q2){
                        if(inq2){ if(*q2=='\\' && q2[1]){ q2+=2; continue; } if(*q2==qc2) inq2=0; q2++; continue; }
                        if(*q2=='"'||*q2=='\''){ inq2=1; qc2=*q2; q2++; continue; }
                        if(*q2=='(') d2++;
                        else if(*q2==')'){ if(d2==0) break; d2--; }
                        q2++;
                    }
                    size_t kl2=(size_t)(q2-kp2);
                    char *kexpr2=(char*)malloc(kl2+1);
                    if(kexpr2){
                        memcpy(kexpr2,kp2,kl2); kexpr2[kl2]=0;
                        Val kv2=eval_expr(rt,e,kexpr2);
                        free(kexpr2);
                        if(rt->flow==FL_NONE){
                            char *ks2=vtos(&kv2); vfree(&kv2);
                            if(!ks2) ks2=Sdup("");
                            Bind *rb2=env_find(e,name);
                            if(rb2 && rb2->v.tag==V_OBJ){
                                Val *rf2=obj_get_ref(&rb2->v,ks2);
                                if(rf2){ char *ss=vtos(rf2); *outv=Vstr(ss?ss:""); free(ss); }
                                else *outv=Vstr("");
                                free(ks2); return 1;
                            }
                            if(rb2 && rb2->v.tag==V_ARR){
                                char *endn=NULL; long long idx=strtoll(ks2,&endn,10);
                                if(!(endn && *ws(endn)==0)) idx=(long long)atof(ks2);
                                if(idx>0) idx=idx-1; else if(rb2->v.a) idx=rb2->v.a->n+idx;
                                if(rb2->v.a && idx>=0 && idx<rb2->v.a->n){ char *ss=vtos(&rb2->v.a->v[idx]); *outv=Vstr(ss?ss:""); free(ss); }
                                else *outv=Vstr("");
                                free(ks2); return 1;
                            }
                            char *fv2=obj_resolve_field_alloc(name,ks2);
                            Bind *fb2=fv2?env_find(e,fv2):NULL; free(fv2);
                            if(fb2){ char *ss=vtos(&fb2->v); *outv=Vstr(ss?ss:""); free(ss); free(ks2); return 1; }
                            *outv=Vstr("");
                            free(ks2); return 1;
                        } else {
                            vfree(&kv2);
                            return 0;
                        }
                    }
                }
            }
        }
    }
    c += 10;
    const char *ce = strstr(c, "*/");
    if(!ce || ce==c) return 0;
    char root[256]; size_t rl=(size_t)(ce-c); if(rl>=sizeof(root)) rl=sizeof(root)-1;
    memcpy(root,c,rl); root[rl]=0;
    const char *mk = strstr(ce, "const char *__ok=(const char*)");
    if(!mk) return 0;
    const char *kp = mk + strlen("const char *__ok=(const char*)");
    kp = ws(kp);
    if(*kp != '(') return 0;
    int d=0, inq=0; char qc=0; const char *q=kp;
    while(*q){
        if(inq){ if(*q=='\\' && q[1]){ q+=2; continue; } if(*q==qc) inq=0; q++; continue; }
        if(*q=='"' || *q=='\''){ inq=1; qc=*q; q++; continue; }
        if(*q=='(') d++;
        else if(*q==')'){ d--; if(d==0){ q++; break; } }
        q++;
    }
    if(d!=0) return 0;
    size_t kl=(size_t)((q-1)-(kp+1));
    char *kexpr=(char*)malloc(kl+1);
    if(!kexpr) return 0;
    memcpy(kexpr,kp+1,kl); kexpr[kl]=0;
    Val kv=eval_expr(rt,e,kexpr);
    free(kexpr);
    if(rt->flow!=FL_NONE){ vfree(&kv); return 0; }
    char *ks=vtos(&kv); vfree(&kv);
    if(!ks) ks=Sdup("");
    char *fv=obj_resolve_field_alloc(root, ks);
    Bind *fb=fv?env_find(e,fv):NULL;
    free(fv);
    if(fb){
        char *s2=vtos(&fb->v);
        *outv=Vstr(s2?s2:"");
        free(s2); free(ks);
        return 1;
    }
    Bind *rb=env_find(e, root);
    if(rb && rb->v.tag==V_OBJ){
        Val *rf=obj_get_ref(&rb->v, ks);
        if(rf){ char *s2=vtos(rf); *outv=Vstr(s2?s2:""); free(s2); }
        else *outv=Vstr("");
        free(ks);
        return 1;
    }
    if(obj_lookup(root)){
        *outv=Vstr("");
        free(ks);
        return 1;
    }
    free(ks);
    return 0;
}

static int eval_stmt_expr_value(R*rt, Env*e, const char *body, Val *outv){
    if(!body) return 0;
    if(strstr(body,"/*ltngobj:") && (strstr(body,"const char *__ok=") || strstr(body,"__okk=") || strstr(body,"_ltng_objh_unbox("))){
        return eval_obj_key_snapshot_body(rt,e,body,outv);
    }
    /* Value-consumed copy-chain UFCS / call-result stmt-expr. */
    if(strstr(body,"_ltng_arr_copy(") && strstr(body,"__fres")){
        Val cv=Vnull();
        if(eval_copy_chain(rt,e,body,&cv)){ *outv=cv; return 1; }
        vfree(&cv);
        if(rt->flow==FL_ERR) return 0;
        rt->flow=FL_NONE; rt->err[0]=0;
    }
    /* Mutating method on an indexed nested array (writeback stmt-expr). */
    if(strstr(body,"_ltng_arr_writeback_ah(")){
        Val mv=Vnull();
        int mr=eval_indexed_nested_arr_mut(rt,e,body,&mv);
        if(mr){ *outv=mv; return 1; }
        vfree(&mv);
        return 0;
    }
    /* Pure chained jagged array index read. */
    if(pure_jagged_read_body(body)){
        const char *addp = strstr(body,"__i0 + (");
        if(!addp) return 0;
        addp += strlen("__i0 + (");
        char rname[256]={0}; size_t ri=0;
        while((isalnum((unsigned char)addp[ri])||addp[ri]=='_') && ri+1<sizeof(rname)){ rname[ri]=addp[ri]; ri++; } rname[ri]=0;
        char *sfx=strstr(rname,"__ah"); if(sfx) *sfx=0;
        Bind *rb=rname[0]?env_find(e,rname):NULL;
        if(!rb || (rb->v.tag!=V_ARR && rb->v.tag!=V_STR)) return 0;
        Val cur = vcopy(&rb->v);
        if(cur.tag==V_STR) varr_ensure_pipe(&cur);
        int ok = (cur.tag==V_ARR && cur.a);
        const char *scan=body;
        int level=0;
        while(ok && (scan=strstr(scan,"(int)("))!=NULL){
            const char *ip=scan+strlen("(int)(");
            int d=1; const char *q=ip;
            while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
            char ibuf[256]; size_t il=(size_t)(q-ip);
            if(il==0 || il>=sizeof(ibuf)){ ok=0; break; }
            memcpy(ibuf,ip,il); ibuf[il]=0;
            const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
            if(rt->flow!=FL_NONE || *ws(ep)!=0){ vfree(&iv); ok=0; break; }
            long long idx=vtoi(&iv); vfree(&iv);
            long long i0 = idx>0?idx-1:(long long)cur.a->n+idx;
            if(idx==0 || i0<0 || i0>=cur.a->n){ vfree(&cur); cur=Vstr(""); break; }
            Val nxt = vcopy(&cur.a->v[i0]);
            if(nxt.tag==V_STR) varr_ensure_pipe(&nxt);
            vfree(&cur); cur=nxt; level++;
            if(strstr(q,"(int)(") && (cur.tag!=V_ARR || !cur.a)){
                vfree(&cur); cur=Vstr(""); break;
            }
            scan=q;
            if(level>4){ ok=0; break; }
        }
        if(ok && level>=2){
            if(strstr(body,"int __rlen=__lah?__lah->len:0;")){
                if(cur.tag==V_ARR && cur.a){ long long n=cur.a->n; vfree(&cur); *outv=Vint(n); return 1; }
                vfree(&cur); *outv=Vstr(""); return 1;
            }
            *outv=cur; return 1;
        }
        vfree(&cur);
        rt->flow=FL_NONE; rt->err[0]=0;
        return 0;
    }
    /* Copy or length of an indexed nested array element. */
    if(strstr(body,"int __i0 = (int)(") && strstr(body,"_ltng_arr_get(") &&
       (strstr(body,"_ltng_ah_new_copy(") || strstr(body,"int __r=__ah?__ah->len:0;"))){
        Val el=Vnull();
        if(eval_indexed_nested_arr_elem(rt,e,body,&el)){
            if(strstr(body,"int __r=__ah?__ah->len:0;")){
                long long n=el.a->n; vfree(&el); *outv=Vint(n); return 1;
            }
            Val cp=Varr();
            for(int k=0;k<el.a->n;k++) varr_push(&cp, vcopy(&el.a->v[k]));
            vfree(&el); *outv=cp; return 1;
        }
        vfree(&el);
    }
    /* Single-level indexed nested array read / query (contains, indexof, obj field). */
    if(strstr(body,"int __i0 = (int)(") && strstr(body,"_ltng_arr_get(") &&
       !strstr(body,"_ltng_arr_writeback_ah(") && !strstr(body,"const char *__av0 =")){
        Val el=Vnull();
        if(eval_indexed_nested_elem(rt,e,body,&el)){
            if(strstr(body,"_ltng_objh_field(")){
                Val fv=Vnull(); int r=apply_arr_get_objfield_suffix(rt,body,&el,&fv);
                vfree(&el);
                if(r==1){ *outv=fv; return 1; }
                vfree(&fv);
                return 0;
            }
            const char *ct = strstr(body,"_ltng_arr_contains(");
            const char *io = strstr(body,"_ltng_arr_indexof(");
            if(ct || io){
                Val cv=Vnull();
                if(el.tag==V_ARR && el.a && eval_lowered_fmt_var(rt,e,body,"__cv",&cv)){
                    char *cs=vtos(&cv); vfree(&cv);
                    long long found=(ct?1:0);
                    for(int k=0;k<el.a->n;k++){
                        char *es=vtos(&el.a->v[k]);
                        if(es && cs && strcmp(es,cs)==0){ found=ct?1:k+1; free(es); break; }
                        free(es);
                    }
                    free(cs); vfree(&el); *outv=(ct?Vbool(found!=0):Vint(found)); return 1;
                }
                vfree(&cv); vfree(&el);
                return 0;
            }
            /* Pure single-level indexed element read. */
            int pure=1; const char *scan=body;
            while((scan=strstr(scan,"_ltng_"))!=NULL){
                if(scan>body && scan[-1]=='_'){ scan+=6; continue; }
                if(strncmp(scan,"_ltng_throw_value(",18)==0){ scan+=18; continue; }
                if(strncmp(scan,"_ltng_arr_get(",14)==0){ scan+=14; continue; }
                if(strncmp(scan,"_ltng_ah_unbox(",15)==0){ scan+=15; continue; }
                if(strncmp(scan,"_ltng_ah ",9)==0){ scan+=9; continue; }
                if(strncmp(scan,"_ltng_arr_",10)==0){ pure=0; break; }
                scan+=6;
            }
            if(pure){ *outv=el; return 1; }
            vfree(&el);
        } else vfree(&el);
    }
    return 0;
}

static Val parse_primary(R*rt, Env*e, const char**pp){
    const char*p=ws(*pp);
    if(!*p){ *pp=p; return Vnull(); }
    /* narrow lowered statement expression used as a value */
    if(p[0]=='(' && p[1]=='{' && strstr(p,"_ltng_arr_get(")){
        const char *endp=stmt_expr_end(p);
        if(endp){
            char *body=(char*)malloc((size_t)(endp-p-2)+1);
            if(body){
                size_t bl=(size_t)(endp-p-2);
                memcpy(body,p+2,bl); body[bl]=0;
                Val sv=Vnull();
                if(eval_stmt_expr_value(rt,e,body,&sv)){
                    free(body); *pp=endp; return sv;
                }
                free(body);
                if(rt->flow==FL_ERR) return Vnull();
                rt->flow=FL_NONE; rt->err[0]=0;
            }
        }
    }
    /* embedded lowered call: ident(_ltng_v_null(), ...) */
    if((isalpha((unsigned char)*p)||*p=='_')){
        const char *id0=p; const char *q=p; while(isalnum((unsigned char)*q)||*q=='_') q++;
        const char *q2=ws(q);
        if(*q2=='(' && strncmp(ws(q2+1),"_ltng_v_null()",14)==0){
            int depth=0; const char *qe=q2;
            while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0){ qe++; break; } } qe++; }
            size_t n=(size_t)(qe-id0);
            if(n>0 && n<4096){
                char tmp[4096]; memcpy(tmp,id0,n); tmp[n]=0;
                Val rv = try_eval_lowered_call(rt,e,tmp);
                if(rt->flow!=FL_UNSUP){ *pp=qe; return rv; }
                vfree(&rv); rt->flow=FL_NONE; rt->err[0]=0;
            }
        }
        /* embedded indirect call: __ltng_call_indirect(fn, _ltng_v_null(), line, col, argc, ...) */
        if(strncmp(id0,"__ltng_call_indirect(",22)==0){
            int depth=0; const char *qe=id0;
            while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0){ qe++; break; } } qe++; }
            size_t n=(size_t)(qe-id0);
            if(n>0 && n<4096){
                char tmp[4096]; memcpy(tmp,id0,n); tmp[n]=0;
                /* evaluate via eval_node-like path by constructing a fake lowered expr? */
                /* simplest: reuse try_eval_lowered_call-like manual parse here */
                const char *p2 = tmp + 22; p2=ws(p2);
                char callee[256]={0};
                if(*p2=='"'){ p2++; size_t bi=0; while(*p2 && *p2!='"' && bi+1<sizeof(callee)){ if(*p2=='\\'&&p2[1]){p2++; callee[bi++]=*p2++; } else callee[bi++]=*p2++; } if(*p2=='"') p2++; callee[bi]=0; }
                else { size_t bi=0; while(*p2 && (isalnum((unsigned char)*p2)||*p2=='_') && bi+1<sizeof(callee)) callee[bi++]=*p2++; callee[bi]=0; }
                p2=ws(p2); if(*p2==',') p2++; p2=ws(p2);
                if(strncmp(p2,"_ltng_v_null()",14)==0){
                    p2+=14; p2=ws(p2);
                    if(*p2==','){ p2++; (void)strtol(p2,(char**)&p2,10); p2=ws(p2); }
                    if(*p2==','){ p2++; (void)strtol(p2,(char**)&p2,10); p2=ws(p2); }
                    if(*p2==','){ p2++; (void)strtol(p2,(char**)&p2,10); p2=ws(p2); }
                    Val argv2[32]; int argc2=0; int ok=1;
                    while(*p2 && *p2!=')' && argc2<32){
                        p2=ws(p2); if(*p2==','){ p2++; continue; } if(*p2==')') break;
                        int depth2=0; const char *qe2=p2; while(*qe2){ if(*qe2=='(') depth2++; else if(*qe2==')'){ if(depth2==0) break; depth2--; } else if(*qe2==',' && depth2==0) break; qe2++; }
                        char atmp[2048]; size_t an=(size_t)(qe2-p2); if(an==0||an>=sizeof(atmp)){ ok=0; break; }
                        memcpy(atmp,p2,an); atmp[an]=0;
                        Val av=Vnull(); int got=0;
                        if(strstr(atmp,"_ltng_v_null()")){
                            av = try_eval_lowered_call(rt,e,atmp);
                            if(rt->flow==FL_UNSUP){ rt->flow=FL_NONE; rt->err[0]=0; vfree(&av); av=Vnull(); }
                            else got=1;
                        }
                        if(!got && strncmp(atmp,"_ltng_v_int(",12)==0){ const char *iq=atmp+12; while(*iq=='('||*iq==' ') { if(strncmp(iq,"(long long)",11)==0) iq+=11; else iq++; } char *endp=NULL; long long vv=strtoll(iq,&endp,10); if(endp&&endp!=iq){ av=Vint(vv); got=1; } }
                        if(!got && (strncmp(atmp,"_ltng_v_num(",12)==0||strncmp(atmp,"_ltng_v_float(",14)==0)){ const char *iq=(atmp[9]=='n')?atmp+12:atmp+14; while(*iq=='('||*iq==' ') { if(strncmp(iq,"(double)",8)==0) iq+=8; else iq++; } char *endp=NULL; double vv=strtod(iq,&endp); if(endp&&endp!=iq){ av=Vfloat(vv); got=1; } }
                        if(!got && (strncmp(atmp,"_ltng_v_from_cstr(",18)==0||strncmp(atmp,"_ltng_v_string(",15)==0)){
                            const char *iq=atmp + (strncmp(atmp,"_ltng_v_string(",15)==0?15:18); iq=ws(iq);
                            if(*iq=='"'){ char buf[1024]; size_t bi=0; iq++; while(*iq&&*iq!='"'&&bi+1<sizeof(buf)){ if(*iq=='\\'&&iq[1]){iq++; char c=*iq++; if(c=='n')buf[bi++]='\n'; else if(c=='t')buf[bi++]='\t'; else buf[bi++]=c; } else buf[bi++]=*iq++; } buf[bi]=0; av=Vstr(buf); got=1; }
                            else { const char *id0a=iq; while(isalnum((unsigned char)*iq)||*iq=='_') iq++; char vn[256]={0}; size_t vl=(size_t)(iq-id0a); if(vl<sizeof(vn)){ memcpy(vn,id0a,vl); vn[vl]=0; } if(vn[0]){ Bind *b=env_find(e,vn); av=b?vcopy(&b->v):Vnull(); got=1; } }
                        }
                        if(!got && strcmp(atmp,"_ltng_v_null()")==0){ av=Vnull(); got=1; }
                        if(!got){ const char *ep=atmp; av=eval_expr_p(rt,e,&ep); ep=ws(ep); if(!(rt->flow==FL_NONE && (*ep==0||ep==atmp+an))){ vfree(&av); rt->flow=FL_NONE; rt->err[0]=0; ok=0; break; } got=1; }
                        argv2[argc2++]=av; p2=qe2;
                    }
                    if(ok){
                        const char *fname2 = callee;
                        Bind *cb = env_find(e, callee);
                        if(cb && cb->v.tag==V_STR && cb->v.s) fname2 = cb->v.s;
                        char fnbase2[256]; memset(fnbase2,0,sizeof(fnbase2)); const char *capseg2=NULL;
                        { const char *sep=fname2?strchr(fname2,'\001'):NULL; if(sep){ size_t bl=(size_t)(sep-fname2); if(bl>=sizeof(fnbase2)) bl=sizeof(fnbase2)-1; memcpy(fnbase2,fname2,bl); fnbase2[bl]=0; capseg2=sep+1; fname2=fnbase2; } }
                        ASTNode *fn = find_func(rt,fname2);
                        if(fn){
                            Env *local=env_new(e);
                            if(capseg2) bind_captures(local, capseg2);
                            int pi=0;
                            for(ASTNode*ppar=fn->params; ppar; ppar=ppar->next){
                                const char*pn=(ppar->name&&ppar->name[0])?ppar->name:((ppar->for_var&&ppar->for_var[0])?ppar->for_var:"");
                                int isrest = ppar->is_variadic_rest || (fn->is_variadic && fn->variadic_name && pn && strcmp(pn, fn->variadic_name)==0);
                                if(isrest){ Val arr=Varr(); for(int k=pi;k<argc2;k++) varr_push(&arr, vcopy(&argv2[k])); env_def(local,pn,arr,0,0); pi=argc2; }
                                else if(pi<argc2){ Val pv=vcopy(&argv2[pi]); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); pi++; }
                                else if(ppar->value&&ppar->value[0]) { Val pv=eval_expr(rt,e,ppar->value); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); }
                                else env_def(local,pn,Vnull(),0,0);
                            }
                            if(fn->is_variadic && fn->variadic_name && fn->variadic_name[0] && !env_find_local(local, fn->variadic_name)){
                                Val arr=Varr(); int fixed=0; for(ASTNode*pp=fn->params; pp; pp=pp->next){ if(pp->is_variadic_rest) break; fixed++; }
                                for(int k=fixed;k<argc2;k++) varr_push(&arr, vcopy(&argv2[k]));
                                env_def(local, fn->variadic_name, arr, 0, 0);
                            }
                            const char *prev_func = rt->cur_func; rt->cur_func = fname2;
                            int prev_depth=rt->trace_depth; trace_push(rt,fname2,rt->cur_line,rt->cur_col);
                            exec_list(rt,local,fn->body);
                            rt->trace_depth=prev_depth;
                            rt->cur_func = prev_func;
                            Val rv = Vstr("");
                            if(rt->flow==FL_RET){ vfree(&rv); rv=vcopy(&rt->ret); rt->flow=FL_NONE; vfree(&rt->ret); rt->ret=Vnull(); }
                            coerce_return_type(fn, &rv);
                            env_free(local);
                            for(int i=0;i<argc2;i++) vfree(&argv2[i]);
                            *pp = qe;
                            return rv;
                        }
                    }
                    for(int i=0;i<argc2;i++) vfree(&argv2[i]);
                }
            }
        }
    }
    /* number */
    if(isdigit((unsigned char)*p) || (*p=='.' && isdigit((unsigned char)p[1]))){
        char*end=NULL; double d=strtod(p,&end);
        if(end && end!=p){ int isf=0; for(const char*q=p;q<end;q++) if(*q=='.'||*q=='e'||*q=='E') {isf=1;break;}
            *pp=end; return isf?Vfloat(d):Vint((long long)d);
        }
    }
    /* string literal */
    if(*p=='"'){
        p++; size_t cap=strlen(p)+8; char*buf=(char*)malloc(cap); size_t bi=0;
        while(*p && *p!='"'){
            if(*p=='\\'){
                p++;
                if(*p=='n'){ buf[bi++]='\n'; p++; }
                else if(*p=='t'){ buf[bi++]='\t'; p++; }
                else if(*p=='r'){ buf[bi++]='\r'; p++; }
                else if(*p=='\\'){ buf[bi++]='\\'; p++; }
                else if(*p=='"'){ buf[bi++]='"'; p++; }
                else if(*p=='0'){ buf[bi++]='\0'; p++; }
                else { buf[bi++]=*p; if(*p) p++; }
            } else { buf[bi++]=*p++; }
            if(bi+4>=cap){ cap*=2; char*nb=(char*)realloc(buf,cap); if(!nb) break; buf=nb; }
        }
        if(*p=='"') p++;
        buf[bi]=0; *pp=p; Val v=Vstr(buf); free(buf); return v;
    }
    /* char literal */
    if(*p=='\''){
        p++; char c=0; if(*p=='\\'){ p++; if(*p=='n') c='\n'; else if(*p=='t') c='\t'; else if(*p=='0') c=0; else c=*p; p++; } else { c=*p; if(*p) p++; }
        if(*p=='\'') p++;
        char t[2]={c,0}; *pp=p; return Vstr(t);
    }
    /* paren or C-cast */
    if(*p=='('){
        /* C-style cast: (int)expr, (long long)expr, etc. */
        {
            const char *cp = ws(p+1);
            const char *after = NULL;
            int cast_kind = 0; /* 1=int, 2=float, 3=char */
            if(strncmp(cp,"long long)",10)==0){ after = cp+10; cast_kind=1; }
            else if(strncmp(cp,"double)",7)==0){ after = cp+7; cast_kind=2; }
            else if(strncmp(cp,"float)",6)==0){ after = cp+6; cast_kind=2; }
            else if(strncmp(cp,"long)",5)==0){ after = cp+5; cast_kind=1; }
            else if(strncmp(cp,"int)",4)==0){ after = cp+4; cast_kind=1; }
            else if(strncmp(cp,"char)",5)==0){ after = cp+5; cast_kind=3; }
            if(after){
                *pp = ws(after);
                Val cv = parse_primary(rt,e,pp);
                if(cast_kind==1){ long long iv=vtoi(&cv); vfree(&cv); cv=Vint(iv); }
                else if(cast_kind==2){ double dv=vton(&cv); vfree(&cv); cv=Vfloat(dv); }
                else if(cast_kind==3){ char buf[2]={0,0}; if(cv.tag==V_STR && cv.s && cv.s[0]) buf[0]=cv.s[0]; else buf[0]=(char)vtoi(&cv); vfree(&cv); cv=Vstr(buf); }
                const char *q2 = ws(*pp);
                if(q2 && *q2==')'){ /* consume closing paren of outer grouping if present */ *pp = q2+1; }
                return cv;
            }
        }
        /* GNU statement expr ({ ... }) */
        if(p[1]=='{'){
            const char *q=p+2; int depth=1;
            while(*q && depth>0){
                if(*q=='"' ){ q++; while(*q && *q!='"'){ if(*q=='\\'&&q[1]) q+=2; else q++; } if(*q=='"') q++; continue; }
                if(*q=='\''){ q++; if(*q=='\\'&&q[1]) q+=3; else if(*q) q+=2; continue; }
                if(*q=='{' ) { depth++; q++; continue; }
                if(*q=='}' ) { depth--; if(depth==0){ q++; break; } q++; continue; }
                q++;
            }
            /* q now points after closing } ; expect ) */
            const char *end=q; if(*end==')') end++;
            /* try to extract simple value from stmt expr body */
            size_t blen=(size_t)((end>p+2)?(end-(p+2)):0);
            char *body=(char*)malloc(blen+1); if(body){ memcpy(body,p+2,blen); body[blen]=0; }
            *pp=end;
            if(body){
                if(strstr(body,"/*ltngobj:")){
                    Val ov=Vnull();
                    if(eval_obj_key_snapshot_body(rt,e,body,&ov)){ free(body); return ov; }
                    vfree(&ov); free(body);
                    if(rt->flow==FL_NONE){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported computed obj field read"); }
                    return Vnull();
                }
                if(strstr(body,"LtngValue __cr=") && strstr(body,"/*ltngsync:")){
                    size_t flen=(size_t)(end-p);
                    char *full=(char*)malloc(flen+1);
                    if(full){
                        memcpy(full,p,flen); full[flen]=0;
                        Val r = try_eval_synced_cexpr(rt,e,full);
                        free(full);
                        free(body);
                        return r;
                    }
                }
                /* _ltng_retbuf_fmt("%g",(double)(EXPR)) */
                char *rf=strstr(body,"_ltng_retbuf_fmt(");
                if(rf){
                    const char *fmtq=strchr(rf,'"');
                    if(fmtq){
                        char fmt[32]={0}; fmtq++; size_t fi=0; while(*fmtq && *fmtq!='"' && fi+sizeof(char)<sizeof(fmt)) fmt[fi++]=*fmtq++;
                        if(*fmtq=='"') fmtq++;
                        /* find argument after fmt, */
                        const char *arg=fmtq; while(*arg && *arg!=',') arg++; if(*arg==',') arg++;
                        arg=ws(arg);
                        /* evaluate arg expression */
                        const char *ap=arg; Val av=eval_expr_p(rt,e,&ap);
                        char outb[128];
                        if(strcmp(fmt,"%g")==0 || strcmp(fmt,"%f")==0) snprintf(outb,sizeof(outb),"%g", vton(&av));
                        else if(strcmp(fmt,"%lld")==0 || strcmp(fmt,"%ld")==0) snprintf(outb,sizeof(outb),"%lld", (long long)vtoi(&av));
                        else if(strcmp(fmt,"%d")==0) snprintf(outb,sizeof(outb),"%d", (int)vtoi(&av));
                        else snprintf(outb,sizeof(outb),"%g", vton(&av));
                        vfree(&av); free(body); return Vstr(outb);
                    }
                }
                {
                    Val cv=Vnull(); int cr=eval_typed_rhs_stmt_expr(rt,e,body,&cv);
                    if(cr>0){ free(body); return cv; }
                    if(cr<0){ free(body); return Vnull(); } /* preserve catchable error */
                }
                /* Generic stmt-expr evaluator (narrow, fallback-safe). */
                {
                    size_t slen=(size_t)(end-p);
                    char *sfull=(char*)malloc(slen+1);
                    if(sfull){
                        memcpy(sfull,p,slen); sfull[slen]=0;
                        Val sv=Vnull();
                        if(eval_stmt_expr_value(rt,e,sfull,&sv)){ free(sfull); free(body); return sv; }
                        free(sfull);
                        if(rt->flow==FL_ERR){ free(body); return Vnull(); }
                        rt->flow=FL_NONE; rt->err[0]=0;
                    }
                }
                /* Narrow: pure multi-level jagged array index read stmt-expr.
                 * ({ int __i0 = (int)(I0); ... __i0 + (ROOT__ah->len); ...
                 *     const char *__av0 = _ltng_arr_get(ROOT__ah->d, ..., __i0); ...
                 *     __ii1 = (int)(I1); ... _ltng_arena_push(__cur); }) */
                if(body && strstr(body,"int __i0 = (int)(") && strstr(body,"const char *__av0 = _ltng_arr_get(") &&
                   strstr(body,"_ltng_arena_push(__cur);") &&
                   !strstr(body,"_ltng_arr_push") && !strstr(body,"_ltng_arr_set") && !strstr(body,"_ltng_arr_pop") &&
                   !strstr(body,"_ltng_arr_copy(") && !strstr(body,"_ltng_arr_slice(") && !strstr(body,"_ltng_arr_sort") &&
                   !strstr(body,"_ltng_arr_reverse") && !strstr(body,"_ltng_arr_insert") && !strstr(body,"_ltng_arr_remove")){
                    const char *addp = strstr(body,"__i0 + (");
                    if(addp){
                        addp += strlen("__i0 + (");
                        char rname[256]={0}; size_t ri=0;
                        while((isalnum((unsigned char)addp[ri])||addp[ri]=='_') && ri+1<sizeof(rname)){ rname[ri]=addp[ri]; ri++; } rname[ri]=0;
                        char *sfx=strstr(rname,"__ah"); if(sfx) *sfx=0;
                        Bind *rb=rname[0]?env_find(e,rname):NULL;
                        if(rb && (rb->v.tag==V_ARR || rb->v.tag==V_STR)){
                            Val cur = vcopy(&rb->v);
                            if(cur.tag==V_STR) varr_ensure_pipe(&cur);
                            int ok = (cur.tag==V_ARR && cur.a);
                            const char *scan=body;
                            int level=0;
                            while(ok && (scan=strstr(scan,"(int)("))!=NULL){
                                const char *ip=scan+strlen("(int)(");
                                int d=1; const char *q=ip;
                                while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
                                char ibuf[256]; size_t il=(size_t)(q-ip);
                                if(il>=sizeof(ibuf)){ ok=0; break; }
                                memcpy(ibuf,ip,il); ibuf[il]=0;
                                const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
                                if(rt->flow!=FL_NONE || *ws(ep)!=0){ vfree(&iv); ok=0; break; }
                                long long idx=vtoi(&iv); vfree(&iv);
                                long long i0 = idx>0?idx-1:(long long)cur.a->n+idx;
                                if(idx==0 || i0<0 || i0>=cur.a->n){ ok=0; break; }
                                Val nxt = vcopy(&cur.a->v[i0]);
                                if(nxt.tag==V_STR) varr_ensure_pipe(&nxt);
                                vfree(&cur); cur=nxt; level++;
                                scan=q;
                                if(level>4){ ok=0; break; }
                            }
                            if(ok && level>=2){ free(body); return cur; }
                            vfree(&cur);
                            rt->flow=FL_NONE; rt->err[0]=0;
                        }
                    }
                }
                /* Narrow: int element read via atoll(_ltng_v_cstr(__ah->d[__i])) returning __rv. */
                if(body && strstr(body,"_ltng_ah_unbox(") && strstr(body,"atoll(_ltng_v_cstr(__ah->d[__i]))") && strstr(body,"int __i=(int)(") &&
                   (strstr(body,"__rv=atoll(") || strstr(body,"__rv = atoll(")) &&
                   !strstr(body,"_ltng_arr_push") && !strstr(body,"_ltng_arr_pop") && !strstr(body,"_ltng_arr_set") && !strstr(body,"_ltng_arr_insert") && !strstr(body,"_ltng_arr_remove") && !strstr(body,"_ltng_arr_sort") && !strstr(body,"_ltng_arr_reverse") && !strstr(body,"_ltng_arr_copy(") && !strstr(body,"_ltng_arr_slice(") && !strstr(body,"_ltng_arr_get(")){
                    const char *unb = strstr(body,"_ltng_ah_unbox(");
                    const char *idxp = strstr(body,"int __i=(int)(");
                    if(unb && idxp){
                        unb += strlen("_ltng_ah_unbox(");
                        const char *pname = unb;
                        if(strncmp(pname,"_ltng_ah_pack(",14)==0) pname += 14;
                        pname = ws(pname);
                        char aname[256]={0}; size_t ai=0; while(pname[ai] && (isalnum((unsigned char)pname[ai])||pname[ai]=='_') && ai+1<sizeof(aname)){ aname[ai]=pname[ai]; ai++; } aname[ai]=0;
                        char rawname2[256]; snprintf(rawname2,sizeof(rawname2),"%s",aname);
                        char *sfx2=strstr(aname,"__ah"); if(sfx2) *sfx2=0;
                        Bind *b = aname[0]?env_find(e,aname):NULL;
                        if(!b && rawname2[0]) b=env_find(e,rawname2);
                        idxp += strlen("int __i=(int)(");
                        const char *ep=idxp; Val iv=eval_expr_p(rt,e,&ep);
                        if(rt->flow==FL_NONE && b && b->v.tag==V_ARR && b->v.a){
                            long long idx=vtoi(&iv); vfree(&iv);
                            long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
                            if(i0>=0 && i0<b->v.a->n){ Val el=vcopy(&b->v.a->v[i0]); long long n=vtoi(&el); vfree(&el); free(body); return Vint(n); }
                            free(body); return Vint(0);
                        }
                        vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0;
                    }
                }
                /* Narrow: pure read of element from unboxed array (stmt-expr), preserve object identity. */
                if(body && strstr(body,"_ltng_ah_unbox(") && strstr(body,"__r=_ltng_v_cstr(__ah->d[__i])") && strstr(body,"int __i=(int)(") &&
                   !strstr(body,"_ltng_arr_push") && !strstr(body,"_ltng_arr_pop") && !strstr(body,"_ltng_arr_set") && !strstr(body,"_ltng_arr_insert") && !strstr(body,"_ltng_arr_remove") && !strstr(body,"_ltng_arr_sort") && !strstr(body,"_ltng_arr_reverse") && !strstr(body,"_ltng_arr_copy(") && !strstr(body,"_ltng_arr_slice(") && !strstr(body,"_ltng_arr_get(")){
                    const char *unb = strstr(body,"_ltng_ah_unbox(");
                    const char *idxp = strstr(body,"int __i=(int)(");
                    if(unb && idxp){
                        unb += strlen("_ltng_ah_unbox(");
                        const char *pname = unb;
                        if(strncmp(pname,"_ltng_ah_pack(",14)==0) pname += 14;
                        pname = ws(pname);
                        char aname[256]={0}; size_t ai=0; while(pname[ai] && (isalnum((unsigned char)pname[ai])||pname[ai]=='_') && ai+1<sizeof(aname)){ aname[ai]=pname[ai]; ai++; } aname[ai]=0;
                        char rawname2[256]; snprintf(rawname2,sizeof(rawname2),"%s",aname);
                        char *sfx2=strstr(aname,"__ah"); if(sfx2) *sfx2=0;
                        Bind *b = aname[0]?env_find(e,aname):NULL;
                        if(!b && rawname2[0]) b=env_find(e,rawname2);
                        idxp += strlen("int __i=(int)(");
                        const char *ep=idxp; Val iv=eval_expr_p(rt,e,&ep);
                        if(rt->flow==FL_NONE && b && b->v.tag==V_ARR && b->v.a){
                            long long idx=vtoi(&iv); vfree(&iv);
                            long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
                            if(idx!=0 && i0>=0 && i0<b->v.a->n){ Val outv=vcopy(&b->v.a->v[i0]); free(body); return outv; }
                            free(body); return Vnull();
                        }
                        vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0;
                    }
                }
                /* _ltng_arr_get(...) pattern: only pure, single-get reads are
                 * safe to evaluate here. The lowered __idx temporary is not
                 * bound in the interpreter, so the index must come from the
                 * literal/simple __i0 initializer. */
                if(strstr(body,"_ltng_arr_get(")){
                    if(!pure_arr_get_body(body)){
                        free(body); rt->flow=FL_UNSUP;
                        snprintf(rt->err,sizeof(rt->err),"unsupported compound array access");
                        return Vnull();
                    }
                    long long idx=0;
                    int ir=eval_i0_from_body(rt,e,body,&idx);
                    if(ir<0){ free(body); return Vnull(); } /* preserve catchable error */
                    if(!ir){
                        Val mv=Vnull(); int mr=eval_multidim_arr_get(rt,e,body,&mv);
                        if(mr==-1){ free(body); return Vnull(); }
                        if(mr==1){ free(body); return mv; }
                        free(body); rt->flow=FL_UNSUP;
                        snprintf(rt->err,sizeof(rt->err),"unsupported array index");
                        return Vnull();
                    }
                    char *ag=strstr(body,"_ltng_arr_get(");
                    const char *ap2=ag + strlen("_ltng_arr_get(");
                    /* arr__ah->d, arr__ah->len, idx */
                    ap2=ws(ap2);
                    const char *id0=ap2; while(isalnum((unsigned char)*ap2)||*ap2=='_') ap2++;
                    char aname[256]={0}; size_t an=(size_t)(ap2-id0); if(an>=sizeof(aname)) an=sizeof(aname)-1; memcpy(aname,id0,an); aname[an]='\0';
                    /* strip __ah->d */
                    char *sfx=strstr(aname,"__ah"); if(sfx) *sfx=0;
                    Bind *b=env_find(e,aname);
                    if(b && b->v.tag==V_STR) varr_ensure_pipe(&b->v);
                    if(b && b->v.tag==V_STR && b->v.s && strstr(b->v.s, ", ")){
                        Val arr = Varr(); char *tmp=Sdup(b->v.s); char *save=NULL; char *tok=strtok_r(tmp,",",&save);
                        while(tok){ while(*tok==' '||*tok=='\t') tok++; char *endp2=tok+strlen(tok); while(endp2>tok && (endp2[-1]==' '||endp2[-1]=='\t')) endp2--; *endp2=0; if(*tok) varr_push(&arr,Vstr(tok)); tok=strtok_r(NULL,",",&save); }
                        free(tmp); vfree(&b->v); b->v=arr;
                    }
                    if(b && b->v.tag==V_ARR && b->v.a && idx!=0){
                        long long n=b->v.a->n;
                        long long i0 = idx>0 ? idx-1 : n+idx;
                        if(i0>=0 && i0<n){
                            Val rv=vcopy(&b->v.a->v[i0]);
                            Val out=Vnull(); int ar=apply_arr_get_objfield_suffix(rt, body, &rv, &out);
                            if(ar!=0){ vfree(&rv); free(body); return out; }
                            free(body); return rv;
                        }
                        /* out of bounds: native arr_get returns ""/0 depending on context */
                        if(strstr(body,"atoll(") || strstr(body,"atof(")){
                            int isf = (strstr(body,"atof(")!=NULL);
                            free(body); return isf?Vfloat(0.0):Vint(0);
                        }
                        free(body); return Vstr("");
                    }
                    if(idx==0 && b && b->v.tag==V_ARR){
                        free(body); rt_throw(rt,"Error","Array index 0 is invalid (1-based indexing)",0,0); return Vnull();
                    }
                    free(body); rt->flow=FL_UNSUP;
                    snprintf(rt->err,sizeof(rt->err),"unsupported array index");
                    return Vnull();
                }
                /* fallback: variadic call stmt-expr pattern */
                if(strstr(body,"_ltng_v_null()") && strstr(body,"__rn") && strstr(body,"__rv") && strstr(body,"_ltng_ds_fmt")){
                    const char *callm2 = strstr(body, "_ltng_v_null()");
                    if(callm2){
                        const char *lp2 = callm2; while(lp2>body && lp2[-1]==' ') lp2--;
                        if(lp2>body && lp2[-1]=='('){
                            const char *fnend2 = lp2-1; const char *fnstart2=fnend2;
                            while(fnstart2>body && (isalnum((unsigned char)fnstart2[-1])||fnstart2[-1]=='_')) fnstart2--;
                            char fname2[128]={0}; size_t fnl=(size_t)(fnend2-fnstart2); if(fnl<sizeof(fname2)){ memcpy(fname2,fnstart2,fnl); fname2[fnl]=0; }
                            if(fname2[0] && strncmp(fname2,"_ltng_",6)!=0){
                                Val vargs[64]; int vargc=0; int okv=1;
                                const char *scan = body;
                                while((scan = strstr(scan, "_ltng_ds_fmt(\"%s\", _ltng_v_cstr(")) != NULL && vargc < 64){
                                    const char *inner = scan + strlen("_ltng_ds_fmt(\"%s\", _ltng_v_cstr(");
                                    int depth2=1; const char *qe2=inner;
                                    while(*qe2 && depth2>0){ if(*qe2=='(') depth2++; else if(*qe2==')'){ depth2--; if(depth2==0) break; } qe2++; }
                                    if(*qe2==')'){
                                        char tmp2[2048]; size_t tn=(size_t)(qe2-inner); if(tn>=sizeof(tmp2)) tn=sizeof(tmp2)-1; memcpy(tmp2,inner,tn); tmp2[tn]=0;
                                        const char *ep2=tmp2; Val av=eval_expr_p(rt,e,&ep2); ep2=ws(ep2);
                                        if(rt->flow==FL_NONE && (*ep2==0||ep2==tmp2+tn)){ vargs[vargc++]=av; scan=qe2+1; continue; }
                                        vfree(&av); rt->flow=FL_NONE; rt->err[0]=0; okv=0; break;
                                    } else { okv=0; break; }
                                }
                                /* Never run a variadic call with partially extracted args. */
                                if(okv && vargc != count_vfmt_segments(body)) okv=0;
                                if(okv){
                                    ASTNode *fn = find_func(rt,fname2);
                                    if(fn){
                                        Env *local=env_new(e);
                                        int pi=0;
                                        for(ASTNode*ppar=fn->params; ppar; ppar=ppar->next){
                                            const char*pn=(ppar->name&&ppar->name[0])?ppar->name:((ppar->for_var&&ppar->for_var[0])?ppar->for_var:"");
                                            int isrest = ppar->is_variadic_rest || (fn->is_variadic && fn->variadic_name && pn && strcmp(pn, fn->variadic_name)==0);
                                            if(isrest){ Val arr=Varr(); for(int k=pi;k<vargc;k++) varr_push(&arr, vcopy(&vargs[k])); env_def(local,pn,arr,0,0); pi=vargc; }
                                            else if(pi<vargc){ Val pv=vcopy(&vargs[pi]); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); pi++; }
                                            else if(ppar->value&&ppar->value[0]) { Val pv=eval_expr(rt,e,ppar->value); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); }
                                            else env_def(local,pn,Vnull(),0,0);
                                        }
                                        if(fn->is_variadic && fn->variadic_name && fn->variadic_name[0] && !env_find_local(local, fn->variadic_name)){
                                            Val arr=Varr(); int fixed=0; for(ASTNode*pp=fn->params; pp; pp=pp->next){ if(pp->is_variadic_rest) break; fixed++; }
                                            for(int k=fixed;k<vargc;k++) varr_push(&arr, vcopy(&vargs[k]));
                                            env_def(local, fn->variadic_name, arr, 0, 0);
                                        }
                                        exec_list(rt,local,fn->body);
                                        Val rv=Vstr("");
                                        if(rt->flow==FL_RET){ vfree(&rv); rv=vcopy(&rt->ret); rt->flow=FL_NONE; vfree(&rt->ret); rt->ret=Vnull(); }
                            coerce_return_type(fn, &rv);
                                        env_free(local);
                                        for(int i=0;i<vargc;i++) vfree(&vargs[i]);
                                        free(body); return rv;
                                    }
                                }
                                for(int i=0;i<vargc;i++) vfree(&vargs[i]);
                            }
                        }
                    }
                }
                /* narrow: bool-string post inc/dec: ({ long long _t = (long long)(VAR[0]=='t'||VAR[0]=='1'?1:0); snprintf(VAR, sizeof(VAR), "%lld", _t +/- 1); _t; }) */
                {
                    const char *bt = strstr(body, "[0]=='t'||");
                    const char *sn = strstr(body, "snprintf(");
                    if(bt && sn && strstr(body, "_t =") && strstr(body, "); _t;")){
                        /* extract var name before [0]=='t' */
                        const char *vn1 = bt;
                        const char *vn0 = vn1;
                        while(vn0>body && (isalnum((unsigned char)vn0[-1])||vn0[-1]=='_')) vn0--;
                        char vname[256]={0}; size_t vnl=(size_t)(vn1-vn0);
                        /* verify snprintf uses same var */
                        const char *sn0 = sn + 9; while(*sn0==' '||*sn0=='\t') sn0++;
                        const char *sn1 = sn0; while(isalnum((unsigned char)*sn1)||*sn1=='_') sn1++;
                        char sname[256]={0}; size_t snl=(size_t)(sn1-sn0);
                        if(vnl>0 && vnl<sizeof(vname) && snl>0 && snl<sizeof(sname)){
                            memcpy(vname,vn0,vnl); vname[vnl]=0; memcpy(sname,sn0,snl); sname[snl]=0;
                            if(strcmp(vname,sname)==0){
                                int delta = 0;
                                if(strstr(body, "_t + 1")) delta = 1;
                                else if(strstr(body, "_t - 1")) delta = -1;
                                if(delta!=0){
                                    Bind *vb = env_find(e, vname);
                                    if(vb){
                                        long long oldv = vtoi(&vb->v);
                                        long long newv = oldv + delta;
                                        vfree(&vb->v); vb->v = Vint(newv);
                                        free(body); return Vint(oldv);
                                    }
                                }
                            }
                        }
                    }
                }
                /* narrow: numeric string-backed pre/post inc/dec stmt-expr
                 * pre:  ({ long long _n = (long long)(atoll(VAR) +/- 1); snprintf(VAR, sizeof(VAR), "%lld", _n); _n; })
                 * post: ({ long long _o = (long long)atoll(VAR); snprintf(VAR, sizeof(VAR), "%lld", (long long)(_o +/- 1)); _o; }) */
                {
                    const char *at = strstr(body, "atoll(");
                    const char *sn = strstr(body, "snprintf(");
                    if(at && sn){
                        /* extract var name from atoll(VAR) */
                        const char *vn0 = at + 6;
                        while(*vn0==' '||*vn0=='\t') vn0++;
                        const char *vn1 = vn0;
                        while(isalnum((unsigned char)*vn1)||*vn1=='_') vn1++;
                        char vname[256]={0}; size_t vnl=(size_t)(vn1-vn0);
                        /* extract var name from snprintf(VAR, */
                        const char *sn0 = sn + 9;
                        while(*sn0==' '||*sn0=='\t') sn0++;
                        const char *sn1 = sn0;
                        while(isalnum((unsigned char)*sn1)||*sn1=='_') sn1++;
                        char sname[256]={0}; size_t snl=(size_t)(sn1-sn0);
                        if(vnl>0 && vnl<sizeof(vname) && snl>0 && snl<sizeof(sname)){
                            memcpy(vname,vn0,vnl); vname[vnl]=0;
                            memcpy(sname,sn0,snl); sname[snl]=0;
                            if(strcmp(vname,sname)==0){
                                /* determine delta */
                                int delta = 0;
                                const char *plus = strstr(at, "+ 1");
                                const char *minus = strstr(at, "- 1");
                                /* prefer the one closest to atoll */
                                if(plus && (!minus || plus < minus)) delta = 1;
                                else if(minus) delta = -1;
                                /* pre vs post: pre has "_n = (long long)(atoll..." and returns _n; post has "_o = (long long)atoll..." and returns _o */
                                int is_post = (strstr(body, "_o =") != NULL && strstr(body, "); _o;") != NULL);
                                int is_pre = (strstr(body, "_n =") != NULL && strstr(body, "); _n;") != NULL);
                                if(delta != 0 && (is_pre || is_post)){
                                    Bind *b = env_find(e, vname);
                                    if(b){
                                        long long oldv = vtoi(&b->v);
                                        long long newv = oldv + delta;
                                        char nb[64]; snprintf(nb,sizeof(nb),"%lld", newv);
                                        vfree(&b->v); b->v = Vstr(nb);
                                        free(body);
                                        return Vint(is_post ? oldv : newv);
                                    }
                                }
                            }
                        }
                    }
                }
                /* narrow: float string-backed pre/post inc/dec stmt-expr
                 * pre:  ({ double _n = (double)(atof(VAR) +/- 1.0); snprintf(VAR, sizeof(VAR), "%g", _n); _n; })
                 * post: ({ double _t = atof(VAR); snprintf(VAR, sizeof(VAR), "%g", _t +/- 1.0); _t; }) */
                {
                    const char *at = strstr(body, "atof(");
                    const char *sn = strstr(body, "snprintf(");
                    int is_pre = strstr(body, "double _n =") && strstr(body, "); _n;");
                    int is_post = strstr(body, "double _t =") && strstr(body, "); _t;");
                    if(at && sn && strstr(body, "\"%g\"") && (is_pre || is_post)){
                        const char *vn0 = at + 5;
                        while(*vn0==' '||*vn0=='\t') vn0++;
                        const char *vn1 = vn0;
                        while(isalnum((unsigned char)*vn1)||*vn1=='_') vn1++;
                        const char *sn0 = sn + 9;
                        while(*sn0==' '||*sn0=='\t') sn0++;
                        const char *sn1 = sn0;
                        while(isalnum((unsigned char)*sn1)||*sn1=='_') sn1++;
                        char vname[256]={0}, sname[256]={0};
                        size_t vnl=(size_t)(vn1-vn0), snl=(size_t)(sn1-sn0);
                        if(vnl>0 && vnl<sizeof(vname) && snl>0 && snl<sizeof(sname)){
                            memcpy(vname,vn0,vnl); vname[vnl]=0;
                            memcpy(sname,sn0,snl); sname[snl]=0;
                            if(strcmp(vname,sname)==0){
                                const char *plus = strstr(body, "+ 1.0");
                                const char *minus = strstr(body, "- 1.0");
                                int delta = (plus && !minus) ? 1 : ((minus && !plus) ? -1 : 0);
                                if(delta!=0){
                                    Bind *b = env_find(e, vname);
                                    if(b){
                                        double oldd = vton(&b->v);
                                        double newd = oldd + (double)delta;
                                        char nb[64]; snprintf(nb,sizeof(nb),"%g", newd);
                                        vfree(&b->v); b->v = Vstr(nb);
                                        free(body);
                                        return Vfloat(is_post ? oldd : newd);
                                    }
                                }
                            }
                        }
                    }
                }
                /* fallback: look for last _ltng_* call or last expression line; try to eval _ltng_concat_dyn */
                char *cd=strstr(body,"_ltng_concat_dyn(");
                if(cd){ const char *cp=cd; Val rv=eval_expr_p(rt,e,&cp); if(rt->flow==FL_NONE){ free(body); return rv; } vfree(&rv); rt->flow=FL_NONE; rt->err[0]=0; }
                /* try objh-build stmt-expr */
                if(strstr(body, "_ltng_objh_new(")){
                    Val vobj = Vobj();
                    obj_set(&vobj, "\001objh", Vint(1));
                    const char *_sp = body;
                    int _ok = 1;
                    while((_sp = strstr(_sp, "_ltng_objh_set(__oh,")) != NULL){
                        _sp += strlen("_ltng_objh_set(__oh,");
                        if(*_sp != '"'){ _ok=0; break; }
                        _sp++;
                        const char *_ke = strchr(_sp,'"');
                        if(!_ke){ _ok=0; break; }
                        char _key[256]={0}; size_t _kl=(size_t)(_ke-_sp); if(_kl>=sizeof(_key)) _kl=sizeof(_key)-1; memcpy(_key,_sp,_kl); _key[_kl]=0;
                        const char *_vp = _ke+1;
                        if(*_vp==',') _vp++;
                        while(*_vp==' ') _vp++;
                        Val _fv = Vnull();
                        if(*_vp=='"'){
                            _vp++; const char *_ve=_vp; while(*_ve && *_ve!='"'){ if(*_ve=='\\'&&_ve[1]) _ve++; _ve++; }
                            char _val[1024]={0}; size_t _vl=0; const char *_r=_vp; while(_r<_ve && _vl<sizeof(_val)-1){ if(*_r=='\\'&&_r[1]){ _r++; _val[_vl++]=*_r++; } else _val[_vl++]=*_r++; } _val[_vl]=0;
                            _fv = Vstr(_val);
                            _sp = _ve;
                        } else {
                            const char *_ve = _vp;
                            int _pd=0;
                            while(*_ve){ if(*_ve=='(') _pd++; else if(*_ve==')'){ if(_pd==0) break; _pd--; } else if(*_ve==',' && _pd==0) break; _ve++; }
                            char _vexpr[1024]={0}; size_t _vl=(size_t)(_ve-_vp); if(_vl>=sizeof(_vexpr)) _vl=sizeof(_vexpr)-1; memcpy(_vexpr,_vp,_vl); _vexpr[_vl]=0;
                            while(_vl>0 && (_vexpr[_vl-1]==' '||_vexpr[_vl-1]=='\t')) _vexpr[--_vl]=0;
                            char _vname[256]={0};
                            char *_qmark=strchr(_vexpr,'?');
                            if(_qmark){ size_t _nl=(size_t)(_qmark-_vexpr); if(_nl>=sizeof(_vname)) _nl=sizeof(_vname)-1; memcpy(_vname,_vexpr,_nl); _vname[_nl]=0; }
                            else { strncpy(_vname,_vexpr,sizeof(_vname)-1); }
                            char *_vn=_vname; while(*_vn==' ') _vn++;
                            char *_en=_vn+strlen(_vn); while(_en>_vn && (_en[-1]==' '||_en[-1]=='\t')) *--_en=0;
                            if(_vn[0]){ Bind *_vb = env_find(e, _vn); if(_vb) _fv = vcopy(&_vb->v); else { _ok=0; obj_set(&vobj,_key,_fv); break; } }
                            _sp = _ve;
                        }
                        obj_set(&vobj, _key, _fv);
                    }
                    if(_ok){ free(body); return vobj; }
                    vfree(&vobj);
                }
                free(body);
            }
            rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported stmt-expr"); return Vnull();
        }
        const char*q=p+1; q=ws(q);
        /* cast (long long) (double) (int) (float) */
        if(strncmp(q,"long long",9)==0 || strncmp(q,"double",6)==0 || strncmp(q,"int",3)==0 || strncmp(q,"float",5)==0){
            int to_int = (strncmp(q,"long long",9)==0 || strncmp(q,"int",3)==0);
            int to_dbl = (strncmp(q,"double",6)==0 || strncmp(q,"float",5)==0);
            const char*q2=q;
            if(strncmp(q2,"long long",9)==0) q2+=9; else if(strncmp(q2,"double",6)==0) q2+=6; else if(strncmp(q2,"float",5)==0) q2+=5; else q2+=3;
            q2=ws(q2);
            if(*q2==')'){
                q2++; *pp=q2;
                Val inner=parse_primary(rt,e,pp);
                if(to_int){ long long iv=vtoi(&inner); vfree(&inner); return Vint(iv); }
                if(to_dbl){ double dv=vton(&inner); vfree(&inner); return Vfloat(dv); }
                return inner;
            }
        }
        p++; Val v=eval_expr_p(rt,e,&p); p=ws(p); if(*p==')') p++; *pp=p; return v;
    }
    /* identifier / call */
    if(isalpha((unsigned char)*p) || *p=='_'){
        char*id=ident_tok(&p); *pp=p;
        if(!id) return Vnull();
        if(strcmp(id,"true")==0){ free(id); return Vbool(1); }
        if(strcmp(id,"false")==0){ free(id); return Vbool(0); }
        if(strcmp(id,"null")==0){ free(id); return Vnull(); }
        /* builtins/wrappers */
        if(strcmp(id,"_ltng_v_null")==0 && ws(*pp)[0]=='('){
            p=ws(*pp)+1; p=ws(p); if(*p==')') p++; *pp=p; free(id); return Vnull();
        }
        if((strcmp(id,"atof")==0||strcmp(id,"atoll")==0||strcmp(id,"atoi")==0) && ws(*pp)[0]=='('){
            p=ws(*pp)+1; Val inner=eval_expr_p(rt,e,&p); p=ws(p); if(*p==')') p++; *pp=p;
            if(strcmp(id,"atof")==0){ double dv=vton(&inner); vfree(&inner); free(id); return Vfloat(dv); }
            long long iv=vtoi(&inner); vfree(&inner); free(id); return Vint(iv);
        }
        /* handle cast-like (long long) already done; handle _ltng_ds_new("...") */
        if(strcmp(id,"_ltng_ds_new")==0 && ws(*pp)[0]=='('){
            p=ws(*pp)+1; Val inner=eval_expr_p(rt,e,&p); p=ws(p); if(*p==')') p++; *pp=p; free(id); return inner;
        }
        /* simple runtime wrappers */
        if((strcmp(id,"_ltng_v_cstr")==0 || strcmp(id,"_ltng_v_numstr")==0 || strcmp(id,"_ltng_v_intstr")==0 || strcmp(id,"_ltng_v_from_cstr")==0 || strcmp(id,"_ltng_v_from_cstr_dyn")==0 || strcmp(id,"_ltng_v_string")==0 || strcmp(id,"_ltng_v_ah")==0 || strcmp(id,"_ltng_ah_box")==0) && ws(*pp)[0]=='('){
            p=ws(*pp)+1; Val inner=eval_expr_p(rt,e,&p); p=ws(p); if(*p==')') p++; *pp=p; free(id); return inner;
        }
        if((strcmp(id,"_ltng_v_int")==0 || strcmp(id,"_ltng_v_num")==0 || strcmp(id,"_ltng_v_float")==0 || strcmp(id,"_ltng_ad")==0) && ws(*pp)[0]=='('){
            p=ws(*pp)+1; Val inner=eval_expr_p(rt,e,&p); p=ws(p); if(*p==')') p++; *pp=p; free(id);
            if(inner.tag==V_STR){ double d=atof(inner.s?inner.s:"0"); vfree(&inner); return Vfloat(d); }
            return inner;
        }
        if(strcmp(id,"_ltng_v_bool")==0 && ws(*pp)[0]=='('){
            p=ws(*pp)+1; Val inner=eval_expr_p(rt,e,&p); p=ws(p); if(*p==')') p++; *pp=p; free(id); return Vbool(vtruth(&inner));
        }
        if(strcmp(id,"_ltng_arr_get")==0 && ws(*pp)[0]=='('){
            /* _ltng_arr_get(name__ah->d, name__ah->len, idx) */
            const char *callp = ws(*pp)+1;
            const char *p1 = ws(callp);
            const char *id0p=p1; while(isalnum((unsigned char)*p1)||*p1=='_') p1++;
            char aname[256]={0}; size_t anm=(size_t)(p1-id0p); if(anm<sizeof(aname)){ memcpy(aname,id0p,anm); aname[anm]=0; }
            char *sfx2=strstr(aname,"__ah"); if(sfx2) *sfx2=0;
            /* find 3rd arg */
            int depth2=1, argn2=1; const char *cur2=ws(callp); const char *arg3=NULL;
            while(*cur2 && depth2>0){
                if(*cur2=='('){ depth2++; cur2++; continue; }
                if(*cur2==')'){ depth2--; if(depth2==0) break; cur2++; continue; }
                if(*cur2==',' && depth2==1){ argn2++; cur2=ws(cur2+1); if(argn2==3){ arg3=cur2; } continue; }
                if(*cur2=='"'){ cur2++; while(*cur2 && *cur2!='"'){ if(*cur2=='\\'&&cur2[1]) cur2+=2; else cur2++; } if(*cur2=='"') cur2++; continue; }
                cur2++;
            }
            if(arg3){
                const char *ip=arg3; Val iv=eval_expr_p(rt,e,&ip);
                long long idx=0;
                if(rt->flow==FL_NONE){
                    idx=vtoi(&iv); vfree(&iv);
                } else {
                    vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0;
                    size_t alen2 = (cur2>arg3)?(size_t)(cur2-arg3):0;
                    char *tmp=(char*)malloc(alen2+1);
                    int okidx=0;
                    if(tmp){ memcpy(tmp,arg3,alen2); tmp[alen2]=0; okidx = (eval_i0_from_body(rt,e,tmp,&idx)==1); free(tmp); }
                    if(!okidx){
                        if(*cur2==')') cur2++;
                        *pp=cur2; free(id);
                        rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported arr_get index");
                        return Vnull();
                    }
                }
                if(*cur2==')') cur2++;
                *pp=cur2; free(id);
                Bind *b=env_find(e,aname);
                if(b && b->v.tag==V_STR) varr_ensure_pipe(&b->v);
                if(b && b->v.tag==V_ARR && b->v.a && idx!=0){
                    long long n=b->v.a->n; long long i0=idx>0?idx-1:n+idx;
                    if(i0>=0 && i0<n) return vcopy(&b->v.a->v[i0]);
                    /* OOB: match context - caller (atoll/atof) will convert; return "" as safe default */
                    return Vstr("");
                }
                if(idx==0 && b && b->v.tag==V_ARR){ rt_throw(rt,"Error","Array index 0 is invalid (1-based indexing)",0,0); return Vnull(); }
                return Vstr("");
            }
            /* fallback: skip */
            depth2=1; cur2=ws(callp); while(*cur2&&depth2>0){ if(*cur2=='(') depth2++; else if(*cur2==')'){ depth2--; if(depth2==0) break; } cur2++; }
            if(*cur2==')') cur2++;
            *pp=cur2; free(id); return Vstr("");
        }
        if(strcmp(id,"_ltng_ah_pack")==0 && ws(*pp)[0]=='('){
            /* _ltng_ah_pack(name__ah->d, name__ah->len, name__ah->cap) */
            p=ws(*pp)+1;
            p=ws(p);
            const char *id0p=p; while(isalnum((unsigned char)*p)||*p=='_') p++;
            char aname[256]={0}; size_t an=(size_t)(p-id0p); if(an<sizeof(aname)){ memcpy(aname,id0p,an); aname[an]=0; }
            char *sfx=strstr(aname,"__ah"); if(sfx) *sfx=0;
            /* skip rest of args */
            int depth=1; while(*p && depth>0){ if(*p=='(') depth++; else if(*p==')'){ depth--; if(depth==0) break; } p++; }
            if(*p==')') p++;
            *pp=p; free(id);
            if(strncmp(aname,"__fi_",5)==0){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"for-in temp array pack"); return Vnull(); }
            Bind *b=env_find(e,aname);
            if(b && b->v.tag==V_ARR) return vcopy(&b->v);
            return Vnull();
        }
        /* function call */
        if(ws(*pp)[0]=='('){
            /* lowered metadata call: name(_ltng_v_null(), line, col, ... ) */
            {
                const char *sc = ws(*pp);
                const char *pmeta = ws(sc+1);
                if(strncmp(pmeta,"_ltng_v_null()",14)==0){
                    int depth=0; const char *qe=sc;
                    while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0){ qe++; break; } } qe++; }
                    if(qe>sc){
                        size_t idl=strlen(id); size_t callen=idl+(size_t)(qe-sc);
                        char *tmp=(char*)malloc(callen+1);
                        if(tmp){
                            memcpy(tmp,id,idl); memcpy(tmp+idl,sc,(size_t)(qe-sc)); tmp[callen]=0;
                            if(getenv("LTNG_INTERP_DEBUG")) fprintf(stderr,"[hook-meta] try %s\n", id);
                            Val r=try_eval_lowered_call(rt,e,tmp);
                            if(rt->flow!=FL_UNSUP){ free(tmp); *pp=qe; free(id); return r; }
                            /* If call was recognized but args couldn't be safely lowered-parsed,
                             * normal arg parsing would misread lowered runtime args and pass wrong values. */
                            if(rt->err[0] && strncmp(rt->err,"unsupported lowered call args",28)==0){
                                free(tmp); free(id); vfree(&r); return Vnull(); /* keep FL_UNSUP */
                            }
                            if(getenv("LTNG_INTERP_DEBUG")) fprintf(stderr,"[hook-meta] unsup %s err=%s\n", id, rt->err);
                            vfree(&r); rt->flow=FL_NONE; rt->err[0]=0; free(tmp);
                        }
                    }
                }
            }
            /* special: __ltng_call_indirect(fn, _ltng_v_null(), line, col, argc, ...) */
            if(strcmp(id,"__ltng_call_indirect")==0){
                const char *sc = ws(*pp);
                int depth=0; const char *qe=sc;
                while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0){ qe++; break; } } qe++; }
                if(qe>sc){
                    size_t idl=strlen(id); size_t callen=idl+(size_t)(qe-sc);
                    char *tmp=(char*)malloc(callen+1);
                    if(tmp){
                        memcpy(tmp,id,idl); memcpy(tmp+idl,sc,(size_t)(qe-sc)); tmp[callen]=0;
                        Val rv=Vnull(); ASTNode *cfn=NULL;
                        int irc = try_eval_indirect_call_expr(rt,e,tmp,&rv,&cfn);
                                        if(irc==1){ box_like_native(&rv, fn_return_hint(cfn)); free(tmp); *pp=qe; free(id); return rv; }
                        if(irc<0){ free(tmp); *pp=qe; free(id); return rv; }
                        vfree(&rv); free(tmp);
                    }
                }
                /* fall through to generic handling/unsup */
                rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported indirect call"); free(id); return Vnull();
            }
            /* special: islocked(varname) */
            if(strcmp(id,"islocked")==0){
                p=ws(*pp)+1; p=ws(p);
                char *vn = ident_tok(&p);
                p=ws(p); if(*p==')') p++; *pp=p;
                int locked=0; if(vn){ Bind *bb=env_find(e,vn); if(bb) locked=bb->is_locked; free(vn); }
                free(id);
                return Vbool(locked);
            }
            /* special: typeof(x) */
            if(strcmp(id,"typeof")==0){
                p=ws(*pp)+1;
                Val inner = eval_expr_p(rt,e,&p);
                p=ws(p); if(*p==')') p++; *pp=p;
                const char *t="null";
                switch(inner.tag){
                    case V_INT: t="int"; break;
                    case V_FLOAT: t="float"; break;
                    case V_NUM: t="num"; break;
                    case V_BOOL: t="bool"; break;
                    case V_STR: t="string"; break;
                    case V_ARR: t="array"; break;
                    case V_OBJ: t="object"; break;
                    default: t="null"; break;
                }
                vfree(&inner); free(id);
                return Vstr(t);
            }
            p=ws(*pp)+1; /* consume ( */
            Val args[32]; int argc=0;
            p=ws(p);
            if(*p!=')'){
                while(*p && *p!=')'){
                    args[argc++]=eval_expr_p(rt,e,&p);
                    p=ws(p);
                    if(*p==','){ p++; p=ws(p); }
                    if(argc>=32) break;
                }
            }
            if(*p==')') p++;
            *pp=p;
            Val r = call_fn_by_name(rt,e,id,argc,args);
            for(int i=0;i<argc;i++) vfree(&args[i]);
            free(id);
            return r;
        }
        /* variable */
        Bind*b=env_find(e,id);
        if(!b){
            /* try stripping __ah suffix (array handle lowered name) */
            size_t il=strlen(id);
            if(il>4 && strcmp(id+il-4,"__ah")==0){ char *base=Sdup(id); base[il-4]=0; b=env_find(e,base); free(base); }
        }
        if(!b){
            /* lowered param name: _ltng_vp_<name> (and common variants) */
            if(strncmp(id,"_ltng_vp_",9)==0 && id[9]) b=env_find(e,id+9);
            else if(strncmp(id,"_ltng_va_",9)==0 && id[9]) b=env_find(e,id+9);
            else if(strncmp(id,"_ltng_p_",8)==0 && id[8]) b=env_find(e,id+8);
        }
        if(!b){
            /* unsupported error-object fields -> fallback */
            size_t il=strlen(id);
            if((il>8 && strcmp(id+il-8,"__trace")==0) || (il>10 && strcmp(id+il-10,"__function")==0) || (il>7 && strcmp(id+il-7,"__stack")==0) ||
               (il>6 && strcmp(id+il-6,".trace")==0) || (il>9 && strcmp(id+il-9,".function")==0)){
                rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported error field: %s", id); free(id); return Vnull();
            }
        }
        if(b){ 
            if(getenv("LTNG_INTERP_DEBUG")) fprintf(stderr,"[lookup] %s -> %s (tag=%d)\n", id, b->v.s?b->v.s:"", b->v.tag);
            Val r=vcopy(&b->v);
            /* postfix: .length / lowered array-handle ->len / [index] */
            for(;;){
                const char *q=ws(*pp);
                if(*q=='-' && q[1]=='>'){
                    const char *fld=q+2; const char *fe=fld;
                    while(isalnum((unsigned char)*fe)||*fe=='_') fe++;
                    size_t fl=(size_t)(fe-fld);
                    if(r.tag==V_ARR && fl==3 && strncmp(fld,"len",3)==0){
                        long long n=r.a?r.a->n:0; vfree(&r); r=Vint(n); *pp=fe; continue;
                    }
                }
                if(*q=='.'){
                    q++; const char *q2=q; char *mem=ident_tok(&q2);
                    if(mem && strcmp(mem,"length")==0){
                        if(r.tag==V_STR){ long long n=(long long)strlen(r.s?r.s:""); vfree(&r); r=Vint(n); *pp=q2; free(mem); continue; }
                        if(r.tag==V_ARR){ long long n=r.a?r.a->n:0; vfree(&r); r=Vint(n); *pp=q2; free(mem); continue; }
                    }
                    if(mem){
                        if(r.tag==V_OBJ){
                            Val *fv=obj_get_ref(&r, mem);
                            if(fv){ Val nv=vcopy(fv); vfree(&r); r=nv; *pp=q2; free(mem); continue; }
                            /* maybe UFCS method on object */
                            const char *q3=ws(q2);
                            if(*q3=='('){
                                /* fall through to UFCS call handling below */
                            } else {
                                vfree(&r); r=Vnull(); *pp=q2; free(mem); continue;
                            }
                        }
                        /* UFCS method call: recv.method(args...) => method(recv, args...) */
                        {
                            const char *q3=ws(q2);
                            if(*q3=='('){
                                q3++; /* consume ( */
                                Val args[32]; int argc=0; args[argc++]=r; /* receiver first; ownership moved */
                                q3=ws(q3);
                                if(*q3!=')'){
                                    for(;;){
                                        args[argc]=eval_expr_p(rt,e,&q3); argc++;
                                        q3=ws(q3);
                                        if(*q3==','){ q3++; continue; }
                                        break;
                                    }
                                }
                                if(*q3==')') q3++;
                                Val rr = call_fn_by_name(rt,e,mem,argc,args);
                                /* args[0] is r (moved) - free it; others were temporaries */
                                vfree(&args[0]);
                                for(int i=1;i<argc;i++) vfree(&args[i]);
                                if(rt->flow!=FL_NONE){ /* propagate error/unsup */ free(mem); free(id); *pp=q3; return rr; }
                                r = rr;
                                *pp=q3;
                                free(mem);
                                continue;
                            }
                        }
                        /* unknown member access -> fallback */
                        char prop[64]; snprintf(prop,sizeof(prop),"%s", mem);
                        free(mem); vfree(&r); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported member access .%s", prop); free(id); return Vnull();
                    }
                    break;
                }
                if(*q=='['){
                    /* flat-multidim chained indexing: m[2][2] on flat array */
                    if(r.tag==V_ARR && r.a){ 
                        int _ndim0 = r.a->ndim;
                        if(_ndim0 >= 1 || _ndim0 == 0){
                        int ndim = r.a->ndim;
                        int dims[8]; for(int d=0;d<ndim && d<8;d++) dims[d]=r.a->dims[d];
                        /* if ndim==1 but multiple chained indices follow and total suggests multidim, infer */
                        if(ndim <= 1){
                            int cnt=0; const char *qq2=q;
                            while(*qq2=='['){ cnt++; qq2++; int dep=1; while(*qq2&&dep){ if(*qq2=='[')dep++; else if(*qq2==']')dep--; if(dep)qq2++; } if(*qq2==']') qq2++; qq2=ws(qq2); }
                            if(cnt > 1){
                                /* infer equal dims */
                                long long total=r.a->n; int dim=0;
                                for(int d=2; d<=64; d++){ long long p=1; int ok2=1; for(int k=0;k<cnt;k++){ p*=d; if(p>total){ ok2=0; break; } } if(ok2 && p==total){ dim=d; break; } }
                                if(dim>0){ ndim=cnt; for(int d=0;d<ndim;d++) dims[d]=dim; }
                            } else {
                                /* no multiple chained indices, keep as-is */
                                if(_ndim0==0) ndim=0;
                            }
                        }
                        if(ndim > 1){
                            long long idxs[8]; int nidx=0;
                            const char *qq=q;
                            while(*qq=='[' && nidx < ndim){
                                qq++;
                                Val idxv=eval_expr_p(rt,e,&qq);
                                qq=ws(qq); if(*qq==']') qq++;
                                idxs[nidx++]=vtoi(&idxv); vfree(&idxv);
                                qq=ws(qq);
                            }
                            if(nidx == ndim){
                                long long flat=0; int ok=1; long long stride=1;
                                long long strides[8];
                                for(int d=ndim-1; d>=0; d--){ strides[d]=stride; stride *= (dims[d]>0?dims[d]:1); }
                                for(int d=0; d<ndim; d++){
                                    long long idx=idxs[d]; long long dimv=dims[d];
                                    if(idx==0){ ok=0; break; }
                                    long long i0 = idx>0 ? idx-1 : dimv + idx;
                                    if(i0<0 || i0>=dimv){ ok=0; break; }
                                    flat += i0 * strides[d];
                                }
                                if(ok && flat>=0 && flat<r.a->n){
                                    Val got=vcopy(&r.a->v[flat]); vfree(&r); r=got; *pp=qq; continue;
                                }
                                vfree(&r); r=Vnull(); *pp=qq; continue;
                            }
                        }
                        /* fall through to normal single-index handling */
                        }
                    }
                    q++; *pp=q; Val idxv=eval_expr_p(rt,e,&q); q=ws(q); if(*q==']') q++; *pp=q;
                    long long idx=vtoi(&idxv); vfree(&idxv);
                    if(r.tag==V_ARR && r.a){
                        long long i0=idx;
                        if(i0==0){ /* 1-based error in real lang; but keep safe */ vfree(&r); r=Vnull(); break; }
                        i0 = i0>0 ? i0-1 : (long long)r.a->n + i0;
                        if(i0>=0 && i0<r.a->n) { Val nv=vcopy(&r.a->v[i0]); vfree(&r); r=nv; continue; }
                        vfree(&r); r=Vnull(); continue;
                    }
                    if(r.tag==V_STR && r.s){
                        long long i0=idx; long long sl=(long long)strlen(r.s);
                        if(i0==0){ vfree(&r); r=Vstr(""); continue; }
                        i0 = i0>0 ? i0-1 : sl + i0;
                        if(i0>=0 && i0<sl){ char c[2]={r.s[i0],0}; vfree(&r); r=Vstr(c); continue; }
                        vfree(&r); r=Vstr(""); continue;
                    }
                    if(r.tag==V_BOOL){
                        const char *bs = r.i ? "true" : "false";
                        long long i0=idx; long long sl=(long long)strlen(bs);
                        /* lowered C uses 0-based; Lightning source uses 1-based */
                        if(i0==0) i0=0; /* 0-based compat for lowered bool-char checks */
                        else i0 = i0>0 ? i0-1 : sl + i0;
                        if(i0>=0 && i0<sl){ char c[2]={bs[i0],0}; vfree(&r); r=Vstr(c); continue; }
                        vfree(&r); r=Vstr(""); continue;
                    }
                    vfree(&r); r=Vnull(); continue;
                }
                break;
            }
            free(id); return r;
        }
        /* maybe mangled name exists as-is */
        free(id);
        return Vnull();
    }
    /* unknown char */
    (*pp)++;
    return Vnull();
}

static int kw_match(const char *p, const char *kw){
    size_t n=strlen(kw);
    if(strncmp(p,kw,n)!=0) return 0;
    char c=p[n];
    return !(isalnum((unsigned char)c)||c=='_');
}
static Val parse_unary(R*rt,Env*e,const char**pp){
    const char*p=ws(*pp);
    if(*p=='!' && p[1]!='='){ p++; *pp=p; Val r=parse_unary(rt,e,pp); int t=vtruth(&r); vfree(&r); return Vbool_cmp(!t); }
    if(kw_match(p,"not")){ p+=3; *pp=p; Val r=parse_unary(rt,e,pp); int t=vtruth(&r); vfree(&r); return Vbool_cmp(!t); }
    if(*p=='-' && p[1]!='-'){ p++; *pp=p; Val r=parse_unary(rt,e,pp); if(r.tag==V_INT){ r.i=-r.i; r.f=-(double)r.i; } else if(r.tag==V_FLOAT){ r.f=-r.f; r.i=(long long)r.f; } else { double d=vton(&r); vfree(&r); r=Vfloat(-d); } return r; }
    if(*p=='+'){ p++; *pp=p; return parse_unary(rt,e,pp); }
    return parse_primary(rt,e,pp);
}
static Val parse_mul(R*rt,Env*e,const char**pp){
    Val l=parse_unary(rt,e,pp);
    for(;;){ if(rt->flow!=FL_NONE){ vfree(&l); return Vnull(); } const char*p=ws(*pp); char op=*p; if(op!='*'&&op!='/'&&op!='%') { *pp=p; return l; } p++; *pp=p; Val r=parse_unary(rt,e,pp); if(rt->flow!=FL_NONE){ vfree(&l); vfree(&r); return Vnull(); }
        if(op=='*'){ if(l.tag==V_INT&&r.tag==V_INT){ l.i*=r.i; vfree(&r); } else { double a=vton(&l),b=vton(&r); vfree(&l); vfree(&r); l=Vfloat(a*b);} }
        else if(op=='/'){ double a=vton(&l),b=vton(&r); int rnull=(r.tag==V_NULL); vfree(&l); if(b==0.0){ vfree(&r); if(rnull || rt->try_depth<=0){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"div by zero"); return Vnull(); } rt_throw(rt,"DivisionError","Division by zero",rt->cur_line,rt->cur_col); return Vnull(); } vfree(&r); l=Vfloat(a/b);} 
        else { long long a=vtoi(&l),b=vtoi(&r); int rnull=(r.tag==V_NULL); vfree(&l); if(b==0){ vfree(&r); if(rnull || rt->try_depth<=0){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"mod by zero"); return Vnull(); } rt_throw(rt,"DivisionError","Modulo by zero",rt->cur_line,rt->cur_col); return Vnull(); } vfree(&r); l=Vint(a%b);} 
    }
}
static Val parse_add(R*rt,Env*e,const char**pp){
    Val l=parse_mul(rt,e,pp);
    for(;;){ const char*p=ws(*pp); char op=*p; if((op!='+'&&op!='-')||p[1]==op){ *pp=p; return l; } p++; *pp=p; Val r=parse_mul(rt,e,pp);
        if(op=='+'){
            if(l.tag==V_STR||r.tag==V_STR){ char*ls=vtos(&l),*rs=vtos(&r); char*ns=_ltng_cfmt("%s%s",ls,rs); vfree(&l); vfree(&r); l=Vstr(ns?ns:""); free(ls); free(rs); free(ns); }
            else if(l.tag==V_INT&&r.tag==V_INT){ l.i+=r.i; vfree(&r); }
            else { double a=vton(&l)+vton(&r); vfree(&l); vfree(&r); l=Vfloat(a); }
        } else {
            if(l.tag==V_INT&&r.tag==V_INT){ l.i-=r.i; vfree(&r); }
            else { double a=vton(&l)-vton(&r); vfree(&l); vfree(&r); l=Vfloat(a); }
        }
    }
}
static Val parse_cmp(R*rt,Env*e,const char**pp){
    Val l=parse_add(rt,e,pp);
    if(rt->flow!=FL_NONE){ vfree(&l); return Vnull(); }
    for(;;){ const char*p=ws(*pp); int op=0; if(p[0]=='='&&p[1]=='='){op=1;p+=2;} else if(p[0]=='!'&&p[1]=='='){op=2;p+=2;} else if(p[0]=='<'&&p[1]=='='){op=5;p+=2;} else if(p[0]=='>'&&p[1]=='='){op=6;p+=2;} else if(p[0]=='<'&&p[1]!='<'){op=3;p+=1;} else if(p[0]=='>'&&p[1]!='>'){op=4;p+=1;} else { *pp=p; return l; }
        *pp=p; Val r=parse_add(rt,e,pp); if(rt->flow!=FL_NONE){ vfree(&l); vfree(&r); return Vnull(); }
        int res=0;
        if((l.tag==V_OBJ && r.tag==V_OBJ) || (l.tag==V_ARR && r.tag==V_ARR)){
            int same = (l.tag==V_OBJ) ? (l.o == r.o) : (l.a == r.a);
            if(op==1) res=same; else if(op==2) res=!same; else { double a=vton(&l),b=vton(&r); if(op==3)res=a<b; else if(op==4)res=a>b; else if(op==5)res=a<=b; else res=a>=b; }
        }
        else if(l.tag==V_STR||r.tag==V_STR){ char*ls=vtos(&l),*rs=vtos(&r); int c=strcmp(ls,rs); free(ls); free(rs); if(op==1)res=c==0; else if(op==2)res=c!=0; else if(op==3)res=c<0; else if(op==4)res=c>0; else if(op==5)res=c<=0; else res=c>=0; }
        else { double a=vton(&l),b=vton(&r); if(op==1)res=a==b; else if(op==2)res=a!=b; else if(op==3)res=a<b; else if(op==4)res=a>b; else if(op==5)res=a<=b; else res=a>=b; }
        vfree(&l); vfree(&r); l=Vbool_cmp(res?1:0);
    }
}
static Val parse_logic(R*rt,Env*e,const char**pp){
    Val l=parse_cmp(rt,e,pp);
    for(;;){ if(rt->flow!=FL_NONE){ vfree(&l); return Vnull(); } const char*p=ws(*pp);
        if(p[0]=='&'&&p[1]=='&'){ p+=2; *pp=p; int lt=vtruth(&l); Val r=parse_cmp(rt,e,pp); if(rt->flow!=FL_NONE){ vfree(&l); vfree(&r); return Vnull(); } int res=lt&&vtruth(&r); vfree(&l); vfree(&r); l=Vbool_cmp(res?1:0); continue; }
        if(p[0]=='|'&&p[1]=='|'){ p+=2; *pp=p; int lt=vtruth(&l); Val r=parse_cmp(rt,e,pp); if(rt->flow!=FL_NONE){ vfree(&l); vfree(&r); return Vnull(); } int res=lt||vtruth(&r); vfree(&l); vfree(&r); l=Vbool_cmp(res?1:0); continue; }
        if(kw_match(p,"and")){ p+=3; *pp=p; int lt=vtruth(&l); Val r=parse_cmp(rt,e,pp); if(rt->flow!=FL_NONE){ vfree(&l); vfree(&r); return Vnull(); } int res=lt&&vtruth(&r); vfree(&l); vfree(&r); l=Vbool_cmp(res?1:0); continue; }
        if(kw_match(p,"or")){ p+=2; *pp=p; int lt=vtruth(&l); Val r=parse_cmp(rt,e,pp); if(rt->flow!=FL_NONE){ vfree(&l); vfree(&r); return Vnull(); } int res=lt||vtruth(&r); vfree(&l); vfree(&r); l=Vbool_cmp(res?1:0); continue; }
        *pp=p; return l; }
}
static Val parse_ternary(R*rt,Env*e,const char**pp){
    Val cond=parse_logic(rt,e,pp);
    if(rt->flow!=FL_NONE){ vfree(&cond); return Vnull(); }
    const char *p=ws(*pp);
    if(*p=='?' && p[1] != '?'){
        p++; *pp=p;
        int take = vtruth(&cond);
        Val a=parse_ternary(rt,e,pp);
        if(rt->flow!=FL_NONE){ vfree(&cond); vfree(&a); return Vnull(); }
        p=ws(*pp);
        if(*p==':'){ p++; *pp=p; Val b=parse_ternary(rt,e,pp); if(rt->flow!=FL_NONE){ vfree(&cond); vfree(&a); vfree(&b); return Vnull(); } if(take){ vfree(&cond); vfree(&b); return a; } else { vfree(&cond); vfree(&a); return b; } }
        /* malformed */
        vfree(&a); vfree(&cond); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"bad ternary"); return Vnull();
    }
    *pp=p; return cond;
}
static Val eval_expr_p(R*rt, Env*e, const char**pp){ if(!pp||!*pp) return Vnull(); return parse_ternary(rt,e,pp); }
static Val eval_expr(R*rt, Env*e, const char*ex){ 
    if(!ex) return Vnull(); 
    if(strstr(ex,"__ltng_call_indirect(")){
        Val rv=Vnull(); ASTNode*cfn=NULL;
        int irc=try_eval_indirect_call_expr(rt,e,ex,&rv,&cfn);
        if(irc==1){ box_like_native(&rv, fn_return_hint(cfn)); return rv; }
        if(irc<0) return Vnull();
        vfree(&rv);
        /* fall through */
    }
    const char*p=ex; return parse_ternary(rt,e,&p); 
}



static void coerce_return_type(ASTNode*fn, Val*out){
    if(!fn||!out||!fn->has_return_type) return;
    if(fn->return_type==TYPE_INT && out->tag!=V_INT){ long long iv=vtoi(out); vfree(out); *out=Vint(iv); }
    else if(fn->return_type==TYPE_FLOAT && out->tag!=V_FLOAT){ double fv=vton(out); vfree(out); *out=Vfloat(fv); }
    else if(fn->return_type==TYPE_NUM && out->tag!=V_INT && out->tag!=V_FLOAT && out->tag!=V_NUM){ double fv=vton(out); vfree(out); *out=Vfloat(fv); }
    else if(fn->return_type==TYPE_STRING && out->tag!=V_STR){ char*s=vtos(out); vfree(out); *out=Vstr(s?s:""); free(s); }
    else if(fn->return_type==TYPE_BOOL && out->tag!=V_BOOL){ int bv=vtruth(out); vfree(out); *out=Vbool(bv); }
}
static int fn_return_hint(ASTNode*fn){
    if(!fn) return 7;
    int h=(int)fn->return_type;
    if(!fn->has_return_type && h==3) h=7;
    if(h<0) h=7;
    return h;
}
/* Mirror native box_ret tagging for dynamic/numeric returns. */
static void box_like_native(Val *out, int type_hint){
    if(!out) return;
    if(out->tag==V_OBJ || out->tag==V_ARR) return; /* preserve object/array values */
    if(type_hint==8){ if(out->tag==V_STR) varr_ensure_pipe(out); return; }
    if(type_hint==0){ long long iv=vtoi(out); vfree(out); *out=Vint(iv); return; }
    if(type_hint==1){ double fv=vton(out); vfree(out); *out=Vfloat(fv); return; }
    if(type_hint==2){ double fv=vton(out); vfree(out); out->tag=V_NUM; out->numf=1; out->f=fv; out->i=(long long)fv; if(out->s) free(out->s); out->s=Sdup(""); return; }
    if(type_hint==5){ int bv=vtruth(out); vfree(out); *out=Vbool(bv); return; }
    if(type_hint==6){ /* object return: preserve V_OBJ */ if(out->tag==V_OBJ) return; char *s=vtos(out); vfree(out); *out=Vstr(s?s:""); free(s); return; }
    if(type_hint==3||type_hint==4||type_hint==9){ char *s=vtos(out); vfree(out); *out=Vstr(s?s:""); free(s); return; }
    {
        if(out->tag==V_OBJ || out->tag==V_ARR || out->tag==V_FUNC) return;
        char *s=vtos(out); const char *p=s?s:"";
        if(strcmp(p,"true")==0 || strcmp(p,"false")==0){ int bv=(strcmp(p,"true")==0); free(s); vfree(out); *out=Vbool(bv); return; }
        if(interp_is_numstr_c(p)){ double fv=atof(p); free(s); vfree(out); out->tag=V_NUM; out->numf=1; out->f=fv; out->i=(long long)fv; out->s=Sdup(""); return; }
        vfree(out); *out=Vstr(p); free(s); return;
    }
}
/* Coerce only when the param carries an explicit/defaulted concrete type.
 * Untyped params may have inferred var_type values and must not be coerced. */
static void coerce_param_type(ASTNode*param, Val*inout){
    if(!param||!inout) return;
    if(param->is_variadic_rest) return;
    if(!param->has_default) return;
    if(param->var_type==TYPE_INT){ long long iv=vtoi(inout); vfree(inout); *inout=Vint(iv); }
    else if(param->var_type==TYPE_FLOAT){ double fv=vton(inout); vfree(inout); *inout=Vfloat(fv); }
    else if(param->var_type==TYPE_NUM){ double fv=vton(inout); vfree(inout); inout->tag=V_NUM; inout->numf=1; inout->f=fv; inout->i=(long long)fv; if(inout->s) free(inout->s); inout->s=Sdup(""); inout->a=NULL; inout->o=NULL; }
    else if(param->var_type==TYPE_BOOL){ int bv=vtruth(inout); vfree(inout); *inout=Vbool(bv); }
    else if(param->var_type==TYPE_STRING || param->var_type==TYPE_CHAR){ char *s=vtos(inout); vfree(inout); *inout=Vstr(s?s:""); free(s); }
}
static void bind_obj_fields_flat(Env*local, const char*param, Val*pv, int depth) {
    if(!pv || pv->tag!=V_OBJ || !pv->o || depth>8) return;
    for(int i=0;i<pv->o->n;i++){
        char *k = pv->o->k ? pv->o->k[i] : NULL;
        if(!k) continue;
        char *_mf=mangle_name_alloc(k);
        char fnm[600]; snprintf(fnm,sizeof(fnm),"%s__%s", param, _mf?_mf:"");
        free(_mf);
        env_def(local, fnm, vcopy(&pv->o->v[i]), 0, 0);
        if(pv->o->v[i].tag==V_OBJ) bind_obj_fields_flat(local, fnm, &pv->o->v[i], depth+1);
    }
}

static Val call_fn_by_name(R*rt, Env*e, const char*name, int argc, Val*argv){
    if(!name) return Vnull();
    if(strcmp(name,"_ltng_v_cstr")==0 || strcmp(name,"_ltng_v_numstr")==0 || strcmp(name,"_ltng_v_intstr")==0 || strcmp(name,"_ltng_v_from_cstr")==0 || strcmp(name,"_ltng_v_from_cstr_dyn")==0 || strcmp(name,"_ltng_v_string")==0){
        if(argc<1) return Vstr("");
        /* preserve objects/arrays; only stringify primitives */
        if(argv[0].tag==V_OBJ || argv[0].tag==V_ARR) return vcopy(&argv[0]);
        return vcopy(&argv[0]);
    }
    if(strcmp(name,"_ltng_retbuf")==0){ return Vstr(""); }
    if(strcmp(name,"_ltng_from_double")==0){ double v = argc>1?vton(&argv[1]):(argc>0?vton(&argv[0]):0.0); char buf[64]; snprintf(buf,sizeof(buf),"%g",v); return Vstr(buf); }
    if(strcmp(name,"_ltng_from_int")==0){ long long v = argc>1?vtoi(&argv[1]):(argc>0?vtoi(&argv[0]):0); char buf[64]; snprintf(buf,sizeof(buf),"%lld",v); return Vstr(buf); }
    if(strcmp(name,"atof")==0){ return Vfloat(argc>0?vton(&argv[0]):0.0); }
    if(strcmp(name,"atoi")==0 || strcmp(name,"atoll")==0){ return Vint(argc>0?vtoi(&argv[0]):0); }
    if(strcmp(name,"tonum")==0 || strcmp(name,"num")==0){
        if(argc<1) return Vint(0);
        if(argv[0].tag==V_INT||argv[0].tag==V_FLOAT||argv[0].tag==V_NUM||argv[0].tag==V_BOOL) return vcopy(&argv[0]);
        char *s=vtos(&argv[0]); const char *t=s?s:""; while(*t==' '||*t=='\t'||*t=='\n'||*t=='\r') t++;
        char *e=NULL; double d=strtod(t,&e); int ok=(e&&e!=t); if(ok){ while(*e==' '||*e=='\t'||*e=='\n'||*e=='\r') e++; ok=(*e==0); }
        if(!ok){ free(s); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"tonum parse unsupported"); return Vnull(); }
        /* preserve int if no decimal/exponent */
        int isf=0; for(const char*q=t;q<e;q++){ if(*q=='.'||*q=='e'||*q=='E'){ isf=1; break; } }
        free(s);
        return isf?Vfloat(d):Vint((long long)d);
    }
    if(strcmp(name,"toint")==0 || strcmp(name,"int")==0){ return Vint(argc>0?vtoi(&argv[0]):0); }
    if(strcmp(name,"tofloat")==0 || strcmp(name,"float")==0){ return Vfloat(argc>0?vton(&argv[0]):0.0); }
    if(strcmp(name,"tobool")==0 || strcmp(name,"bool")==0){
        if(argc<1) return Vbool(0);
        return Vbool(vtruth(&argv[0]));
    }
    if(strcmp(name,"tochar")==0 || strcmp(name,"char")==0){
        if(argc<1) return Vstr("");
        if(argv[0].tag==V_INT || argv[0].tag==V_NUM || argv[0].tag==V_BOOL || argv[0].tag==V_FLOAT){ char c=(char)vtoi(&argv[0]); char tmp[2]={c,0}; return Vstr(tmp); }
        char *s=vtos(&argv[0]);
        if(interp_is_num_str(s)){ char tmp[2]={(char)atoll(s),0}; free(s); return Vstr(tmp); }
        char tmp[2]={0,0}; if(s && s[0]) tmp[0]=s[0]; free(s); return Vstr(tmp);
    }
    if(strcmp(name,"tostring")==0 || strcmp(name,"string")==0 || strcmp(name,"str")==0){
        if(argc<1) return Vstr("");
        if(argv[0].tag==V_BOOL) return Vstr(argv[0].i?"true":"false");
        char *s=vtos(&argv[0]); Val v=Vstr(s?s:""); free(s); return v;
    }
    if(strcmp(name,"_ltng_strict_toint")==0){
        char *s=argc>0?vtos(&argv[0]):Sdup(""); const char *t=s?s:""; while(*t==' '||*t=='\t'||*t=='\n'||*t=='\r') t++;
        /* bool strings */
        const char *te=t+strlen(t); while(te>t && (te[-1]==' '||te[-1]=='\t'||te[-1]=='\n'||te[-1]=='\r')) te--;
        size_t n=(size_t)(te-t);
        if((n==4&&strncmp(t,"true",4)==0)||(n==1&&*t=='t')){ free(s); return Vint(1); }
        if((n==5&&strncmp(t,"false",5)==0)||(n==1&&*t=='f')){ free(s); return Vint(0); }
        const char *p=t; if(*p=='+'||*p=='-') p++; int digits=0,dot=0; for(;*p;p++){ if(isdigit((unsigned char)*p)) digits=1; else if(*p=='.'&&!dot) dot=1; else if(*p==' '||*p=='\t'||*p=='\n'||*p=='\r'){ for(;*p;p++){ if(*p!=' '&&*p!='\t'&&*p!='\n'&&*p!='\r'){ digits=0; break; } } break; } else { digits=0; break; } }
        if(!digits){ char m[320]; snprintf(m,sizeof(m),"cannot convert \"%.200s\" to int", s?s:""); free(s); rt_throw(rt,"ValueError",m,0,0); return Vnull(); }
        long long v=(long long)atoll(t); free(s); return Vint(v);
    }
    if(strcmp(name,"_ltng_strict_tofloat")==0){
        char *s=argc>0?vtos(&argv[0]):Sdup(""); const char *t=s?s:""; while(*t==' '||*t=='\t'||*t=='\n'||*t=='\r') t++;
        const char *te=t+strlen(t); while(te>t && (te[-1]==' '||te[-1]=='\t'||te[-1]=='\n'||te[-1]=='\r')) te--;
        size_t n=(size_t)(te-t);
        if((n==4&&strncmp(t,"true",4)==0)||(n==1&&*t=='t')){ free(s); return Vfloat(1.0); }
        if((n==5&&strncmp(t,"false",5)==0)||(n==1&&*t=='f')){ free(s); return Vfloat(0.0); }
        const char *p=t; if(*p=='+'||*p=='-') p++; int digits=0,dot=0; for(;*p;p++){ if(isdigit((unsigned char)*p)) digits=1; else if(*p=='.'&&!dot) dot=1; else if(*p==' '||*p=='\t'||*p=='\n'||*p=='\r'){ for(;*p;p++){ if(*p!=' '&&*p!='\t'&&*p!='\n'&&*p!='\r'){ digits=0; break; } } break; } else { digits=0; break; } }
        if(!digits){ char m[320]; snprintf(m,sizeof(m),"cannot convert \"%.200s\" to float", s?s:""); free(s); rt_throw(rt,"ValueError",m,0,0); return Vnull(); }
        double v=atof(t); free(s); return Vfloat(v);
    }
    if(strcmp(name,"_ltng_strict_tochar")==0){
        char *s=argc>0?vtos(&argv[0]):Sdup(""); const char *t=s?s:""; while(*t==' '||*t=='\t'||*t=='\n'||*t=='\r') t++;
        /* numeric */
        const char *p=t; if(*p=='+'||*p=='-') p++; int digits=0; for(;*p;p++){ if(isdigit((unsigned char)*p)) digits=1; else if(*p==' '||*p=='\t'||*p=='\n'||*p=='\r'){ for(;*p;p++){ if(*p!=' '&&*p!='\t'&&*p!='\n'&&*p!='\r'){ digits=0; break; } } break; } else { digits=0; break; } }
        if(digits){ int cv=(int)atoll(t); char tmp[2]={(char)cv,0}; free(s); return Vstr(tmp); }
        if(!t[0]){ free(s); rt_throw(rt,"ValueError","cannot convert empty string to char",0,0); return Vnull(); }
        char tmp[2]={t[0],0}; free(s); return Vstr(tmp);
    }
    if(strcmp(name,"_ltng_str_truthy")==0){
        if(argc<1) return Vint(0);
        char *s=vtos(&argv[0]); const char *p=s?s:""; while(*p==' '||*p=='\t'||*p=='\n'||*p=='\r') p++;
        if(!*p){ free(s); return Vint(0); }
        size_t n=strlen(p); while(n>0 && (p[n-1]==' '||p[n-1]=='\t'||p[n-1]=='\n'||p[n-1]=='\r')) n--;
        char *t=(char*)malloc(n+1); if(!t){ free(s); return Vint(1); }
        for(size_t i=0;i<n;i++){ char c=p[i]; if(c>='A'&&c<='Z') c=(char)(c-'A'+'a'); t[i]=c; } t[n]=0;
        int isf=(strcmp(t,"0")==0||strcmp(t,"false")==0||strcmp(t,"f")==0);
        free(t); free(s); return Vint(isf?0:1);
    }
    if(strcmp(name,"_LTNG_DIV_LL")==0){ long long a=argc>0?vtoi(&argv[0]):0; long long b=argc>1?vtoi(&argv[1]):0; if(b==0){ rt_throw(rt,"DivisionError","Division by zero",argc>2?(int)vtoi(&argv[2]):0,argc>3?(int)vtoi(&argv[3]):0); return Vnull(); } return Vint(a/b); }
    if(strcmp(name,"_LTNG_MOD_LL")==0){ long long a=argc>0?vtoi(&argv[0]):0; long long b=argc>1?vtoi(&argv[1]):0; if(b==0){ rt_throw(rt,"DivisionError","Modulo by zero",argc>2?(int)vtoi(&argv[2]):0,argc>3?(int)vtoi(&argv[3]):0); return Vnull(); } return Vint(a%b); }
    if(strcmp(name,"_LTNG_DIV_D")==0){ double a=argc>0?vton(&argv[0]):0.0; double b=argc>1?vton(&argv[1]):0.0; if(b==0.0){ rt_throw(rt,"DivisionError","Division by zero",argc>2?(int)vtoi(&argv[2]):0,argc>3?(int)vtoi(&argv[3]):0); return Vnull(); } return Vfloat(a/b); }
    if(strcmp(name,"_LTNG_FMOD_D")==0){ double a=argc>0?vton(&argv[0]):0.0; double b=argc>1?vton(&argv[1]):0.0; if(b==0.0){ rt_throw(rt,"DivisionError","Modulo by zero",argc>2?(int)vtoi(&argv[2]):0,argc>3?(int)vtoi(&argv[3]):0); return Vnull(); } return Vfloat(fmod(a,b)); }
    if(strcmp(name,"_LTNG_NZDIV_D")==0){ double v=argc>0?vton(&argv[0]):0.0; if(v==0.0){ rt_throw(rt,"DivisionError","Division by zero",argc>1?(int)vtoi(&argv[1]):0,argc>2?(int)vtoi(&argv[2]):0); return Vnull(); } return Vfloat(v); }
    if(strcmp(name,"_LTNG_NZMOD_D")==0){ double v=argc>0?vton(&argv[0]):0.0; if(v==0.0){ rt_throw(rt,"DivisionError","Modulo by zero",argc>1?(int)vtoi(&argv[1]):0,argc>2?(int)vtoi(&argv[2]):0); return Vnull(); } return Vfloat(v); }
    if(strcmp(name,"_LTNG_NZDIV_LL")==0){ long long v=argc>0?vtoi(&argv[0]):0; if(v==0){ rt_throw(rt,"DivisionError","Division by zero",argc>1?(int)vtoi(&argv[1]):0,argc>2?(int)vtoi(&argv[2]):0); return Vnull(); } return Vint(v); }
    if(strcmp(name,"_LTNG_NZMOD_LL")==0){ long long v=argc>0?vtoi(&argv[0]):0; if(v==0){ rt_throw(rt,"DivisionError","Modulo by zero",argc>1?(int)vtoi(&argv[1]):0,argc>2?(int)vtoi(&argv[2]):0); return Vnull(); } return Vint(v); }
    if(strcmp(name,"_ltng_v_typeof_s")==0 || strcmp(name,"_ltng_v_typeof")==0){
        if(argc<1) return Vstr("null");
        const char *t="null";
        switch(argv[0].tag){
            case V_INT: t="int"; break;
            case V_FLOAT: t="float"; break;
            case V_NUM: t="num"; break;
            case V_BOOL: t="bool"; break;
            case V_STR: t="string"; break;
            case V_ARR: t="array"; break;
            case V_OBJ: t="object"; break;
            default: t="null"; break;
        }
        return Vstr(t);
    }
    if(strcmp(name,"_LTNG_DIV_LL")==0){ long long a=argc>0?vtoi(&argv[0]):0; long long b=argc>1?vtoi(&argv[1]):0; if(b==0){ rt_throw(rt,"DivisionError","Division by zero",argc>2?(int)vtoi(&argv[2]):0,argc>3?(int)vtoi(&argv[3]):0); return Vnull(); } return Vint(a/b); }
    if(strcmp(name,"_LTNG_MOD_LL")==0){ long long a=argc>0?vtoi(&argv[0]):0; long long b=argc>1?vtoi(&argv[1]):0; if(b==0){ rt_throw(rt,"DivisionError","Modulo by zero",argc>2?(int)vtoi(&argv[2]):0,argc>3?(int)vtoi(&argv[3]):0); return Vnull(); } return Vint(a%b); }
    if(strcmp(name,"_LTNG_DIV_D")==0){ double a=argc>0?vton(&argv[0]):0.0; double b=argc>1?vton(&argv[1]):0.0; if(b==0.0){ rt_throw(rt,"DivisionError","Division by zero",argc>2?(int)vtoi(&argv[2]):0,argc>3?(int)vtoi(&argv[3]):0); return Vnull(); } return Vfloat(a/b); }
    if(strcmp(name,"_LTNG_FMOD_D")==0){ double a=argc>0?vton(&argv[0]):0.0; double b=argc>1?vton(&argv[1]):0.0; if(b==0.0){ rt_throw(rt,"DivisionError","Modulo by zero",argc>2?(int)vtoi(&argv[2]):0,argc>3?(int)vtoi(&argv[3]):0); return Vnull(); } return Vfloat(fmod(a,b)); }
    if(strcmp(name,"_LTNG_NZDIV_D")==0){ double v=argc>0?vton(&argv[0]):0.0; if(v==0.0){ rt_throw(rt,"DivisionError","Division by zero",argc>1?(int)vtoi(&argv[1]):0,argc>2?(int)vtoi(&argv[2]):0); return Vnull(); } return Vfloat(v); }
    if(strcmp(name,"_LTNG_NZMOD_D")==0){ double v=argc>0?vton(&argv[0]):0.0; if(v==0.0){ rt_throw(rt,"DivisionError","Modulo by zero",argc>1?(int)vtoi(&argv[1]):0,argc>2?(int)vtoi(&argv[2]):0); return Vnull(); } return Vfloat(v); }
    if(strcmp(name,"_LTNG_NZDIV_LL")==0){ long long v=argc>0?vtoi(&argv[0]):0; if(v==0){ rt_throw(rt,"DivisionError","Division by zero",argc>1?(int)vtoi(&argv[1]):0,argc>2?(int)vtoi(&argv[2]):0); return Vnull(); } return Vint(v); }
    if(strcmp(name,"_LTNG_NZMOD_LL")==0){ long long v=argc>0?vtoi(&argv[0]):0; if(v==0){ rt_throw(rt,"DivisionError","Modulo by zero",argc>1?(int)vtoi(&argv[1]):0,argc>2?(int)vtoi(&argv[2]):0); return Vnull(); } return Vint(v); }
    if(strcmp(name,"typeof")==0){
        if(argc<1) return Vstr("null");
        const char *t="null";
        switch(argv[0].tag){
            case V_INT: t="int"; break;
            case V_FLOAT: t="float"; break;
            case V_NUM: t="num"; break;
            case V_BOOL: t="bool"; break;
            case V_STR: t="string"; break;
            case V_ARR: t="array"; break;
            case V_OBJ: t="object"; break;
            default: t="null"; break;
        }
        return Vstr(t);
    }
    if(strcmp(name,"error")==0){
        const char *typ = "Error";
        const char *msg = "error";
        char *t=NULL,*m=NULL;
        if(argc==1){ m=vtos(&argv[0]); msg=m; }
        else if(argc>=2){ t=vtos(&argv[0]); m=vtos(&argv[1]); typ=t; msg=m; }
        snprintf(rt->err_type,sizeof(rt->err_type),"%s",typ);
        snprintf(rt->err_msg,sizeof(rt->err_msg),"%s",msg);
        snprintf(rt->err,sizeof(rt->err),"%s",msg);
        free(t); free(m);
        rt->flow=FL_ERR;
        return Vnull();
    }
    /* builtin runtime helpers (from lowered C) */
    if(strcmp(name,"_ltng_ds_new")==0){ return Vstr(argc>0?vtos(&argv[0]):""); }
    if(strcmp(name,"_ltng_objh_field")==0){
        if(argc>=2){
            char *k = vtos(&argv[1]);
            if(getenv("LTNG_INTERP_DEBUG")) fprintf(stderr,"[objh_field] k=%s tag=%d obj=%p n=%d\n", k?k:"(null)", (int)argv[0].tag, (void*)argv[0].o, (argv[0].tag==V_OBJ&&argv[0].o)?argv[0].o->n:-1);
            if(argv[0].tag==V_OBJ){ Val *fv=obj_get_ref(&argv[0],k?k:""); if(fv){ Val r=vcopy(fv); free(k); return r; } free(k); return Vstr(""); }
            if(argv[0].tag==V_STR && argv[0].s){
                const char *s = argv[0].s;
                if(strncmp(s,"__ltng_objh:",12)==0 || strncmp(s,"__ltng_obj:",11)==0){
                    /* can't fully unpack opaque handle without runtime table; fall through */
                } else {
                    /* maybe pipe-encoded object string */
                    Val ov; memset(&ov,0,sizeof(ov)); ov.tag=V_OBJ; ov.o=NULL;
                    /* try to parse "k|v|k|v" */
                    char *tmp=Sdup(s); if(tmp){
                        char *save=NULL; char *tk=strtok_r(tmp,"|",&save); char *lastk=NULL;
                        while(tk){ if(!lastk){ lastk=Sdup(tk); } else { obj_set(&ov,lastk,Vstr(tk)); free(lastk); lastk=NULL; } tk=strtok_r(NULL,"|",&save); }
                        if(lastk){ obj_set(&ov,lastk,Vstr("")); free(lastk); }
                        free(tmp);
                    }
                    Val *fv=obj_get_ref(&ov,k?k:""); if(fv){ Val r=vcopy(fv); vfree(&ov); free(k); return r; }
                    vfree(&ov); free(k); return Vstr("");
                }
            }
            free(k);
        }
        rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported call: %s", name); return Vnull();
    }
    if(strcmp(name,"_ltng_add_sn")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); char *b=argc>1?vtos(&argv[1]):Sdup(""); char *r=(interp_is_num_str(a)&&interp_is_num_str(b))?_ltng_cfmt("%g",atof(a)+atof(b)):_ltng_cfmt("%s%s",a,b); Val v=Vstr(r?r:""); free(a); free(b); free(r); return v; }
    if(strcmp(name,"_ltng_typeof_dynamic")==0){
        if(argc<1) return Vstr("null");
        char *s=vtos(&argv[0]);
        const char *t;
        if(strcmp(s,"true")==0 || strcmp(s,"false")==0) t="bool";
        else if(interp_is_numstr_c(s)) t="num";
        else t="string";
        free(s); return Vstr(t);
    }
    if(strcmp(name,"_ltng_repeat_dyn")==0){
        /* (const char *s, long long n): mirrors codegen's _ltng_repeat_dyn */
        if(argc<2) return Vstr("");
        long long n=vtoi(&argv[1]); if(n<0) n=0;
        char *s=vtos(&argv[0]); size_t sl=s?strlen(s):0;
        if(n==0 || sl==0){ free(s); return Vstr(""); }
        if((size_t)n > ((size_t)-1 - 1) / sl){
            free(s); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported repeat size"); return Vnull();
        }
        size_t total=(size_t)n*sl;
        char *r=(char*)malloc(total+1);
        if(!r){ free(s); return Vstr(""); }
        for(long long i=0;i<n;i++) memcpy(r+(size_t)i*sl, s, sl);
        r[total]=0;
        free(s);
        Val v=Vstr(r); free(r); return v;
    }
    if(strcmp(name,"_ltng_concat_dyn")==0){
        /* (count, s1, s2, ...) */
        size_t total=1; for(int i=1;i<argc;i++){ char *t=vtos(&argv[i]); total+=strlen(t); free(t); }
        char *r=(char*)malloc(total); if(!r) return Vstr(""); r[0]=0;
        for(int i=1;i<argc;i++){ char *t=vtos(&argv[i]); strcat(r,t); free(t); }
        Val v=Vstr(r); free(r); return v;
    }
    if(strcmp(name,"_ltng_concat")==0){
        size_t total=1; for(int i=0;i<argc;i++){ char *t=vtos(&argv[i]); total+=strlen(t); free(t); }
        char *r=(char*)malloc(total); if(!r) return Vstr(""); r[0]=0;
        for(int i=0;i<argc;i++){ char *t=vtos(&argv[i]); strcat(r,t); free(t); }
        Val v=Vstr(r); free(r); return v;
    }
    if(strcmp(name,"_ltng_strlen_unicode")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); Val v=Vint((long long)strlen(a)); free(a); return v; }
    if(strcmp(name,"_ltng_str_contains")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); char *b=argc>1?vtos(&argv[1]):Sdup(""); Val v=Vbool(strstr(a,b)!=NULL); free(a); free(b); return v; }
    if(strcmp(name,"_ltng_str_indexof")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); char *b=argc>1?vtos(&argv[1]):Sdup(""); char *p=strstr(a,b); Val v=Vint(p?(long long)(p-a+1):-1); free(a); free(b); return v; }
    if(strcmp(name,"_ltng_to_int")==0 || strcmp(name,"_ltng_to_int_v")==0){ return Vint(argc>0?vtoi(&argv[0]):0); }
    if(strcmp(name,"_ltng_to_float")==0 || strcmp(name,"_ltng_to_float_v")==0){ return Vfloat(argc>0?vton(&argv[0]):0.0); }
    if(strcmp(name,"_ltng_to_bool")==0){ return Vbool(argc>0?vtruth(&argv[0]):0); }
    if(strcmp(name,"_ltng_to_num")==0){ double d=argc>0?vton(&argv[0]):0.0; return Vfloat(d); }
    if(strcmp(name,"_ltng_to_string")==0 || strcmp(name,"_ltng_ds_new")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); Val v=Vstr(a); free(a); return v; }
    if(strcmp(name,"strcmp")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); char *b=argc>1?vtos(&argv[1]):Sdup(""); Val v=Vint(strcmp(a,b)); free(a); free(b); return v; }
        if(strcmp(name,"_ltng_streq")==0 || strcmp(name,"_ltng_str_eq")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); char *b=argc>1?vtos(&argv[1]):Sdup(""); Val v=Vbool(strcmp(a,b)==0); free(a); free(b); return v; }
    if(strcmp(name,"_ltng_str_ne")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); char *b=argc>1?vtos(&argv[1]):Sdup(""); Val v=Vbool(strcmp(a,b)!=0); free(a); free(b); return v; }
    if(strcmp(name,"_ltng_str_len")==0 || strcmp(name,"_ltng_len")==0){ if(argc>0 && argv[0].tag==V_ARR && argv[0].a) return Vint(argv[0].a->n); char *a=argc>0?vtos(&argv[0]):Sdup(""); Val v=Vint((long long)strlen(a)); free(a); return v; }
    if(strcmp(name,"_ltng_str_upper")==0 || strcmp(name,"_ltng_upper")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); for(char*p2=a;*p2;p2++) *p2=(char)toupper((unsigned char)*p2); Val v=Vstr(a); free(a); return v; }
    if(strcmp(name,"_ltng_str_lower")==0 || strcmp(name,"_ltng_lower")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); for(char*p2=a;*p2;p2++) *p2=(char)tolower((unsigned char)*p2); Val v=Vstr(a); free(a); return v; }
    if(strcmp(name,"_ltng_str_trim")==0 || strcmp(name,"_ltng_trim")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); size_t i=0; while(a[i]==' '||a[i]=='\t'||a[i]=='\n'||a[i]=='\r') i++; size_t j=strlen(a); while(j>i && (a[j-1]==' '||a[j-1]=='\t'||a[j-1]=='\n'||a[j-1]=='\r')) j--; char *r=(char*)malloc(j-i+1); if(!r) r=Sdup(""); else { memcpy(r,a+i,j-i); r[j-i]=0; } Val v=Vstr(r); free(r); free(a); return v; }
    if(strcmp(name,"_ltng_is_null")==0 || strcmp(name,"_ltng_isnull")==0){ return Vbool(argc<1 || argv[0].tag==V_NULL); }
    if(strcmp(name,"strlen")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); Val v=Vint((long long)strlen(a)); free(a); return v; }
    if(strcmp(name,"atof")==0){ return Vfloat(argc>0?vton(&argv[0]):0.0); }
    if(strcmp(name,"atoll")==0 || strcmp(name,"atoi")==0){ return Vint(argc>0?vtoi(&argv[0]):0); }
    if(strcmp(name,"tostring")==0 || strcmp(name,"toString")==0){ char *a=argc>0?vtos(&argv[0]):Sdup(""); Val v=Vstr(a); free(a); return v; }
    if(strcmp(name,"toint")==0 || strcmp(name,"toInt")==0){ return Vint(argc>0?vtoi(&argv[0]):0); }
    if(strcmp(name,"tofloat")==0 || strcmp(name,"toFloat")==0){ return Vfloat(argc>0?vton(&argv[0]):0.0); }
    if(strcmp(name,"tonum")==0 || strcmp(name,"toNum")==0){ return Vfloat(argc>0?vton(&argv[0]):0.0); }
    if(strcmp(name,"tobool")==0 || strcmp(name,"toBool")==0){ return Vbool(argc>0?vtruth(&argv[0]):0); }
    if(strcmp(name,"len")==0 || strcmp(name,"length")==0){ if(argc>0 && argv[0].tag==V_ARR && argv[0].a) return Vint(argv[0].a->n); char *a=argc>0?vtos(&argv[0]):Sdup(""); Val v=Vint((long long)strlen(a)); free(a); return v; }

    ASTNode *fn = find_func(rt,name);
    if(!fn){
        for(ASTNode*f=rt->prog->functions; f; f=f->next){ if(f->name && strstr(name,f->name)) { fn=f; break; } }
    }
    if(!fn){
        /* Built-in array/string methods (read-only) as UFCS fallback.
         * Only when no user-defined function matches. */
        if(strcmp(name,"contains")==0 && argc>=2){
            if(argv[0].tag==V_ARR && argv[0].a){
                char *needle = vtos(&argv[1]);
                int found=0;
                for(int i=0;i<argv[0].a->n;i++){ char *sv=vtos(&argv[0].a->v[i]); if(sv && needle && strcmp(sv,needle)==0){ found=1; free(sv); break; } free(sv); }
                free(needle);
                return Vstr(found?"true":"false");
            }
            if(argv[0].tag==V_STR){
                char *hay=vtos(&argv[0]); char *needle=vtos(&argv[1]);
                int found=(hay&&needle&&strstr(hay,needle)!=NULL);
                free(hay); free(needle);
                return Vstr(found?"true":"false");
            }
        }
        if(strcmp(name,"indexof")==0 && argc>=2){
            if(argv[0].tag==V_ARR && argv[0].a){
                char *needle = vtos(&argv[1]);
                long long idx=-1;
                for(int i=0;i<argv[0].a->n;i++){ char *sv=vtos(&argv[0].a->v[i]); if(sv && needle && strcmp(sv,needle)==0){ idx=i+1; free(sv); break; } free(sv); }
                free(needle);
                return Vint(idx);
            }
            if(argv[0].tag==V_STR){
                char *hay=vtos(&argv[0]); char *needle=vtos(&argv[1]);
                const char *p=(hay&&needle)?strstr(hay,needle):NULL;
                long long idx=p?(long long)(p-hay+1):-1;
                free(hay); free(needle);
                return Vint(idx);
            }
        }
        rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported call: %s", name); return Vnull();
    }
    Env *local = env_new(e);
    int pi=0; for(ASTNode*p=fn->params; p && pi<argc; p=p->next,pi++){ const char*pn = (p->name && p->name[0])?p->name:((p->for_var&&p->for_var[0])?p->for_var:""); env_def(local,pn,vcopy(&argv[pi]),0,0); }
    for(ASTNode*p=fn->params; p; p=p->next){ const char*pn=(p->name&&p->name[0])?p->name:((p->for_var&&p->for_var[0])?p->for_var:""); if(!env_find_local(local,pn)){ if(p->value&&p->value[0]) env_def(local,pn,eval_expr(rt,e,p->value),0,0); else env_def(local,pn,Vnull(),0,0);} }
    Flow prev=rt->flow; rt->flow=FL_NONE; Val prev_ret=rt->ret; rt->ret=Vnull();
    exec_list(rt,local,fn->body);
    Val out=Vstr("");
    if(rt->flow==FL_RET){ vfree(&out); out=rt->ret; rt->ret=Vnull(); rt->flow=FL_NONE; }
    if(rt->flow==FL_NONE){ rt->flow=prev; rt->ret=prev_ret; }
    if(fn && fn->has_return_type){
        if(fn->return_type==TYPE_INT && out.tag!=V_INT){ long long iv=vtoi(&out); vfree(&out); out=Vint(iv); }
        else if(fn->return_type==TYPE_FLOAT && out.tag!=V_FLOAT){ double fv=vton(&out); vfree(&out); out=Vfloat(fv); }
        else if(fn->return_type==TYPE_NUM && out.tag!=V_INT && out.tag!=V_FLOAT && out.tag!=V_NUM){ double fv=vton(&out); vfree(&out); out=Vfloat(fv); }
        else if(fn->return_type==TYPE_STRING && out.tag!=V_STR){ char*s=vtos(&out); vfree(&out); out=Vstr(s?s:""); free(s); }
        else if(fn->return_type==TYPE_BOOL && out.tag!=V_BOOL){ int bv=vtruth(&out); vfree(&out); out=Vbool(bv); }
    }
    env_free(local);
    return out;
}
static Val call_func_node(R*rt, Env*global_parent, ASTNode*call){
    if(!call) return Vnull();
    const char *name = call->name;
    if(!name) return Vnull();
    if(!name[0]){
        /* lowered writeback stmt-expr (obj-field array mutation): copy temp array back to field */
        const char *v = call->value;
        if(v && v[0]=='(' && v[1]=='{' && strstr(v,"_ltng_arr_writeback_ah(")){
            Val mv=Vnull();
            if(eval_indexed_nested_arr_mut(rt,global_parent,v,&mv)){ return mv; }
            vfree(&mv);
        }
        if(v && strstr(v, "_ltng_ah_unbox(") && strstr(v, "_ltng_arr_copy(")){
            const char *unb = strstr(v, "_ltng_ah_unbox(");
            if(unb){
                unb += strlen("_ltng_ah_unbox(");
                char dest[256]={0}; size_t di=0; while(unb[di] && unb[di]!=')' && di+1<sizeof(dest)){ dest[di]=unb[di]; di++; } dest[di]=0;
                const char *ne = strstr(v, "!=");
                char tmpah[256]={0};
                if(ne){ ne+=2; while(*ne==' ') ne++; size_t ti=0; while(ne[ti] && ne[ti]!=')' && ne[ti]!=' ' && ti+1<sizeof(tmpah)){ tmpah[ti]=ne[ti]; ti++; } tmpah[ti]=0; }
                char tmpname[256]={0}; size_t tl=strlen(tmpah);
                if(tl>4 && strcmp(tmpah+tl-4,"__ah")==0){ memcpy(tmpname,tmpah,tl-4); tmpname[tl-4]=0; }
                Bind *srcb = tmpname[0]?env_find(global_parent,tmpname):NULL;
                Bind *dstb = dest[0]?env_find(global_parent,dest):NULL;
                if(srcb && dstb && srcb->v.tag==V_ARR){ vfree(&dstb->v); dstb->v = vcopy(&srcb->v); return Vnull(); }
            }
        }
        /* Narrow: obj-field array writeback from a method call on an array element.
         * ({ _ltng_ah *__ah=_ltng_ah_unbox(NAME); if(__ah){ int __aidx = ({ int __i0 = (int)(IDX); ... __idx; });
         *    if(__aidx>=0 && __aidx<__ah->len) _ltng_arr_set_elem_s(__ah->d,__aidx,(TEMP)?(TEMP):""); } 0; }) */
        if(v && strstr(v,"_ltng_ah_unbox(") && strstr(v,"int __aidx = ({") && strstr(v,"int __i0 = (int)(") &&
           strstr(v,"_ltng_arr_set_elem_s(") && !strstr(v,"_ltng_arr_copy(") && !strstr(v,"_ltng_arr_push") &&
           !strstr(v,"_ltng_arr_pop") && !strstr(v,"_ltng_arr_insert") && !strstr(v,"_ltng_arr_remove") &&
           !strstr(v,"_ltng_arr_sort") && !strstr(v,"_ltng_arr_reverse") && !strstr(v,"_ltng_arr_slice(")){
            const char *unb = strstr(v,"_ltng_ah_unbox(") + strlen("_ltng_ah_unbox(");
            char aname[256]={0}; size_t ai=0;
            while(unb[ai] && unb[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=unb[ai]; ai++; } aname[ai]=0;
            Bind *b = aname[0]?env_find(global_parent,aname):NULL;
            const char *idxp = strstr(v,"int __i0 = (int)(") + strlen("int __i0 = (int)(");
            const char *ep = idxp; Val iv = eval_expr_p(rt,global_parent,&ep);
            const char *setp = strstr(v,"_ltng_arr_set_elem_s(");
            if(setp){
                setp += strlen("_ltng_arr_set_elem_s(");
                const char *c1 = strchr(setp,',');
                const char *c2 = c1 ? strchr(c1+1,',') : NULL;
                if(c2){
                    const char *vp = ws(c2+1);
                    char tname[256]={0};
                    if(*vp=='('){ const char *q=ws(vp+1); size_t ti=0; while((isalnum((unsigned char)*q)||*q=='_') && ti+1<sizeof(tname)){ tname[ti]=*q; ti++; q++; } tname[ti]=0;
                        const char *q2=ws(q); if(*q2!=')') tname[0]=0; }
                    Bind *tb = tname[0]?env_find(global_parent,tname):NULL;
                    Val vv = tb ? vcopy(&tb->v) : Vnull();
                    int okval = tb ? 1 : 0;
                    if(rt->flow==FL_NONE && b && b->v.tag==V_ARR && b->v.a && okval){
                        long long i0 = vtoi(&iv);
                        if(i0>0) i0--; else i0 += (long long)b->v.a->n;
                        if(i0>=0 && i0<b->v.a->n){ vfree(&b->v.a->v[i0]); b->v.a->v[i0]=vv; }
                        else vfree(&vv);
                        vfree(&iv);
                        return Vnull();
                    }
                    vfree(&vv);
                }
            }
            vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0;
        }
        /* obj-field array element set: unbox + idx + ds_fmt + _ltng_arr_set_elem_s */
        if(v && strstr(v,"_ltng_ah_unbox(") && (strstr(v,"_ltng_arr_set_elem_s(") || strstr(v,"_ltng_arr_set(&"))){
            const char *unb = strstr(v,"_ltng_ah_unbox(");
            unb += strlen("_ltng_ah_unbox(");
            char aname[256]={0}; size_t ai=0; while(unb[ai] && unb[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=unb[ai]; ai++; } aname[ai]=0;
            Bind *b = aname[0]?env_find(global_parent,aname):NULL;
            long long idx=0; int gotidx=0;
            const char *idxp = strstr(v,"__idx=(int)(");
            if(idxp){ idxp += strlen("__idx=(int)("); const char *ep=idxp; Val iv=eval_expr_p(rt,global_parent,&ep); if(rt->flow==FL_NONE){ idx=vtoi(&iv); vfree(&iv); gotidx=1; } else { vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0; } }
            /* parse value */
            Val vv=Vnull(); int gotv=0;
            const char *fmt = strstr(v,"_ltng_ds_fmt(");
            if(fmt){
                if(strstr(fmt,"\"%lld\"")){
                    const char *ll = strstr(fmt,"(long long)(");
                    if(ll){ ll += strlen("(long long)("); const char *ep=ll; Val tv=eval_expr_p(rt,global_parent,&ep); if(rt->flow==FL_NONE){ long long n=vtoi(&tv); vfree(&tv); vv=Vint(n); gotv=1; } else { vfree(&tv); rt->flow=FL_NONE; rt->err[0]=0; } }
                } else if(strstr(fmt,"\"%g\"")){
                    const char *db = strstr(fmt,"(double)(");
                    if(db){ db += strlen("(double)("); const char *ep=db; Val tv=eval_expr_p(rt,global_parent,&ep); if(rt->flow==FL_NONE){ double n=vton(&tv); vfree(&tv); vv=Vfloat(n); gotv=1; } else { vfree(&tv); rt->flow=FL_NONE; rt->err[0]=0; } }
                } else if(strstr(fmt,"\"%s\"")){
                    const char *sp = strstr(fmt,"\"%s\",");
                    if(sp){ sp += 5; sp=ws(sp); Val tv=eval_expr_p(rt,global_parent,&sp); if(rt->flow==FL_NONE){ char *s=vtos(&tv); vv=Vstr(s?s:""); free(s); vfree(&tv); gotv=1; } else { vfree(&tv); rt->flow=FL_NONE; rt->err[0]=0; } }
                }
            }
            if(!gotv){
                /* try literal in _ltng_arr_set_elem_s(__ah->d,__idx,__v) -> look for __v=_ltng_ds_new("...") */
                const char *ds = strstr(v,"_ltng_ds_new(");
                if(ds){ ds += strlen("_ltng_ds_new("); const char *ep=ds; Val tv=eval_expr_p(rt,global_parent,&ep); if(rt->flow==FL_NONE){ vv=tv; gotv=1; } else { vfree(&tv); rt->flow=FL_NONE; rt->err[0]=0; } }
            }
            if(b && b->v.tag==V_ARR && b->v.a && gotidx && gotv){
                long long i0 = idx; /* idx in this lowered form is already 0-based after adjustment */
                /* but pattern may have idx as 1-based in source? we parsed the (int)(...) from __idx=(int)(1) which is 1-based */
                /* the lowered does: if(__idx>0)__idx--; else if(__idx<0)__idx=__ah->len+__idx; so the (int)(1) is 1-based */
                if(i0>0) i0 = i0-1; else if(i0<0) i0 = (long long)b->v.a->n + i0;
                if(i0>=0){
                    while(b->v.a->n <= i0){ varr_push(&b->v, Vstr("")); }
                    vfree(&b->v.a->v[i0]);
                    b->v.a->v[i0]=vv;
                    return Vnull();
                }
            }
            vfree(&vv);
        }
        /* generic: try evaluating lowered value as expression */
        if(v && v[0]){
            const char *pp = v;
            Val rv = eval_expr_p(rt, global_parent, &pp);
            if(rt->flow==FL_NONE) return rv;
            vfree(&rv); rt->flow=FL_NONE; rt->err[0]=0;
        }
        rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported empty call"); return Vnull();
    }
    /* builtin: islocked(var) */
    if(strcmp(name,"islocked")==0){
        ASTNode *a0=call->args;
        const char *vn = (a0 && a0->value) ? a0->value : (a0 && a0->name ? a0->name : NULL);
        if(vn){
            Bind *b=env_find(global_parent, vn);
            return Vbool(b ? b->is_locked : 0);
        }
        return Vbool(0);
    }
    /* builtin: lock/unlock as method calls */
    if(strcmp(name,"lock")==0 || strcmp(name,"unlock")==0){
        rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"lock/unlock not yet supported in interpreter"); return Vnull();
    }
    if(strcmp(name,"error")==0){
        /* evaluate args */
        Val args[8]; int argc=0; ASTNode *a=call->args; while(a && argc<8){ args[argc++]=eval_node(rt, global_parent, a); a=a->next; }
        const char *typ="Error"; const char *msg="error"; char *t=NULL,*m=NULL;
        if(argc==1){ m=vtos(&args[0]); msg=m; }
        else if(argc>=2){ t=vtos(&args[0]); m=vtos(&args[1]); typ=t; msg=m; }
        snprintf(rt->err_type,sizeof(rt->err_type),"%s",typ);
        snprintf(rt->err_msg,sizeof(rt->err_msg),"%s",msg);
        snprintf(rt->err,sizeof(rt->err),"%s",msg);
        free(t); free(m); for(int i=0;i<argc;i++) vfree(&args[i]);
        rt->flow=FL_ERR; return Vnull();
    }
    if(strcmp(name,"warn")==0){
        Val args[8]; int argc=0; ASTNode *a=call->args; while(a && argc<8){ args[argc++]=eval_node(rt, global_parent, a); a=a->next; }
        for(int i=0;i<argc;i++){ char *s=vtos(&args[i]); fprintf(stderr,"Warning: %s\n", s?s:""); free(s); vfree(&args[i]); }
        return Vnull();
    }
    /* numeric/typed conversions with nuanced semantics - fallback for now */
    if(strcmp(name,"num")==0 || strcmp(name,"tonum")==0 || strcmp(name,"toint")==0 || strcmp(name,"tofloat")==0 || strcmp(name,"tobool")==0 || strcmp(name,"int")==0 || strcmp(name,"float")==0 || strcmp(name,"bool")==0){
        rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"conversion builtin not fully supported"); return Vnull();
    }
    ASTNode *fn = find_func(rt, name);
    if(!fn){
        /* try to resolve by scanning: sometimes name is C-mangled */
        for(ASTNode*f=rt->prog->functions; f; f=f->next){ if(f->name && strstr(f->name, name)) { fn=f; break; } }
    }
    if(!fn){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported call: %s", name); return Vnull(); }
    /* eval args (fixed + variadic rest) */
    Val args[64]; int argc=0; const char *sync_name[64]; ObjSchema *sync_sc[64];
    ASTNode *a=call->args;
    while(a && argc<64){
        sync_name[argc]=NULL; sync_sc[argc]=NULL;
        if(a->is_variable && a->value && a->value[0] && (!a->array_index || !a->array_index[0])){
            ObjSchema *_osc = obj_lookup(a->value);
            if(_osc){ Bind *_pb = env_find(global_parent, a->value); if(_pb){ sync_name[argc]=ltng_strdup(a->value); sync_sc[argc]=_osc; args[argc++]=schema_object_val(rt, global_parent, a->value); a=a->next; continue; } }
        }
        args[argc++]=eval_node(rt, global_parent, a); a=a->next;
    }
    a=call->rest_args; while(a && argc<64){ sync_name[argc]=NULL; sync_sc[argc]=NULL; args[argc++]=eval_node(rt, global_parent, a); a=a->next; }
    Env *local = env_new(global_parent);
    /* bind params */
    int pi=0;
    for(ASTNode*p=fn->params; p; p=p->next){
        const char*pn = p->name? (p->name[0]?p->name : (p->for_var?p->for_var:"")) : (p->for_var?p->for_var:"");
        if(!pn||!pn[0]) pn=p->name;
        int isrest = p->is_variadic_rest || (fn->is_variadic && fn->variadic_name && pn && strcmp(pn, fn->variadic_name)==0);
        if(isrest){ Val arr=Varr(); for(int k=pi;k<argc;k++) varr_push(&arr, vcopy(&args[k])); env_def(local,pn,arr,0,0); pi=argc; }
        else if(pi<argc){ env_def(local,pn,vcopy(&args[pi]),0,0); pi++; }
        else if(p->value && p->value[0]) env_def(local, pn, eval_expr(rt, global_parent, p->value), 0, 0);
        else env_def(local, pn, Vnull(), 0, 0);
    }
    if(fn->is_variadic && fn->variadic_name && fn->variadic_name[0] && !env_find_local(local, fn->variadic_name)){
        Val arr=Varr(); int fixed=0; for(ASTNode*pp=fn->params; pp; pp=pp->next){ if(pp->is_variadic_rest) break; fixed++; }
        for(int k=fixed;k<argc;k++) varr_push(&arr, vcopy(&args[k]));
        env_def(local, fn->variadic_name, arr, 0, 0);
    }
    /* make globals accessible: chain local->global */
    local->parent = global_parent;
    Flow prev = rt->flow; rt->flow = FL_NONE;
    Val prev_ret = rt->ret; rt->ret = Vnull();
    const char *prev_func = rt->cur_func; rt->cur_func = name;
    int prev_depth=rt->trace_depth; trace_push(rt,name,(call->line>0?call->line:rt->cur_line),(call->col>0?call->col:rt->cur_col));
    exec_list(rt, local, fn->body);
    rt->trace_depth=prev_depth;
    rt->cur_func = prev_func;
    Val out = Vstr("");
    if(rt->flow==FL_RET){ vfree(&out); out = rt->ret; rt->ret=Vnull(); rt->flow=FL_NONE; }
    else if(rt->flow==FL_NONE){ /* no explicit return -> empty value, matches native */ }
    else { /* EXIT/UNSUP/ERR propagate */ vfree(&out); out=Vnull(); }
    /* restore if not exit/unsup/err */
    if(rt->flow==FL_NONE) { rt->flow = prev; rt->ret = prev_ret; }
    coerce_return_type(fn, &out);
    /* #3 sync back: schema-known var args passed as boxed V_OBJ */
    if(rt->flow==FL_NONE || rt->flow==FL_RET){
        for(int i=0;i<argc;i++){
            if(!sync_name[i] || !sync_sc[i]) continue;
            if(args[i].tag != V_OBJ) continue;
            ObjSchema *sc = sync_sc[i];
            for(int fi=0; fi<sc->count; fi++){
                char *fvname = obj_resolve_field_alloc((char*)sync_name[i], sc->fields[fi].name);
                if(sc->fields[fi].type == TYPE_OBJECT){
                    ObjSchema *sub = obj_lookup(fvname);
                    Val *subv = obj_get_ref(&args[i], sc->fields[fi].name);
                    if(sub && subv && subv->tag==V_OBJ){
                        for(int si=0; si<sub->count; si++){
                            char *sfname = obj_resolve_field_alloc(fvname, sub->fields[si].name);
                            Val *sv = obj_get_ref(subv, sub->fields[si].name);
                            if(sv){ char *ss=vtos(sv); env_set(global_parent, sfname, Vstr(ss?ss:"")); free(ss); }
                            free(sfname);
                        }
                    }
                } else {
                    Val *fv = obj_get_ref(&args[i], sc->fields[fi].name);
                    if(fv){ char *ss=vtos(fv); env_set(global_parent, fvname, Vstr(ss?ss:"")); free(ss); }
                }
                free(fvname);
            }
        }
    }
    local->parent = NULL;
    env_free(local);
    for(int i=0;i<argc;i++){ if(sync_name[i]) free((char*)sync_name[i]); vfree(&args[i]); }
    return out;
}

static char *node_src_expr(R*rt, ASTNode*n){
    if(!n) return NULL;
    if(n->src_expr && n->src_expr[0]) return Sdup(n->src_expr);
    if(rt && rt->src && n->v_sl>0 && n->v_sc>0 && n->v_el>0 && n->v_ec>0){
        return ltng_src_slice(rt->src, n->v_sl, n->v_sc, n->v_el, n->v_ec);
    }
    return NULL;
}
/* Lowered float pre/post inc/dec statement expression. Source spans (++x / x++)
 * cannot express mutation in the interpreter expression parser, so prefer lowered. */
static int is_float_incdec_stmt_expr(const char *s){
    if(!s || s[0]!='(' || s[1]!='{') return 0;
    if(!strstr(s,"atof(") || !strstr(s,"snprintf(") || !strstr(s,"\"%g\"")) return 0;
    return (strstr(s,"double _n =") && strstr(s,"); _n;")) ||
           (strstr(s,"double _t =") && strstr(s,"); _t;"));
}
/* Exact direct lowered object-field read: _ltng_objh_field(IDENT, "FIELD"). */
static int is_direct_objh_field_call(const char *s, char *var, size_t vcap, char *field, size_t fcap){
    if(!s || strncmp(ws(s),"_ltng_objh_field(",17)!=0) return 0;
    const char *p=ws(s)+17;
    const char *id0=p; while(isalnum((unsigned char)*p)||*p=='_') p++;
    size_t il=(size_t)(p-id0);
    if(il==0 || il+1>=vcap) return 0;
    p=ws(p); if(*p!=',') return 0;
    p=ws(p+1); if(*p!='"') return 0;
    p++; size_t fl=0;
    while(p[fl] && p[fl]!='"' && fl+1<fcap){ field[fl]=p[fl]; fl++; }
    field[fl]=0; if(p[fl]!='"') return 0;
    p=ws(p+fl+1); if(*p!=')') return 0;
    p=ws(p+1); if(*p!=0) return 0;
    memcpy(var,id0,il); var[il]=0;
    return field[0]!=0;
}
static int is_special_lowered_expr(const char *s){
    char ov[256], of[256];
    return is_float_incdec_stmt_expr(s) || is_direct_objh_field_call(s,ov,sizeof(ov),of,sizeof(of));
}
static char *node_best_expr(R*rt, ASTNode*n, const char *lowered){
    char *src = node_src_expr(rt,n);
    if(!src) return lowered ? Sdup(lowered) : NULL;
    if(!lowered || !lowered[0]) return src;
    if(is_special_lowered_expr(lowered)){ free(src); return Sdup(lowered); }
    if(strstr(lowered,"/*ltngobj:") || (strstr(lowered,"_ltng_objh_field(") && strchr(src,'['))){ free(src); return Sdup(lowered); }
    int src_simple=1, low_simple=1;
    for(const char*p=src;*p;p++){ if(!(isalnum((unsigned char)*p)||*p=='_'||*p=='.')){ src_simple=0; break; } }
    for(const char*p=lowered;*p;p++){ if(!(isalnum((unsigned char)*p)||*p=='_'||*p=='-'||*p=='.')){ low_simple=0; break; } }
    if(src_simple && low_simple && strcmp(src, lowered)!=0){ free(src); return Sdup(lowered); }
    if(src_simple && !low_simple && (strstr(lowered,"__ah")||strstr(lowered,"_ltng_")||strstr(lowered,"("))){ free(src); return Sdup(lowered); }
    if(strstr(lowered,"_ltng_strict_") || strstr(lowered,"_ltng_str_truthy") || strstr(lowered,"_ltng_to_")){ free(src); return Sdup(lowered); }
    if((strstr(lowered,"_LTNG_NZDIV_") || strstr(lowered,"_LTNG_DIV_D(") || strstr(lowered,"_LTNG_FMOD_D(") || strstr(lowered,"_LTNG_MOD_LL(") || strstr(lowered,"_LTNG_NZMOD_")) &&
       !strstr(lowered,"({") && !strstr(lowered,"_ltng_arr_") && !strstr(lowered,"_ltng_ah_") && !strstr(lowered,"_ltng_obj_") && !strstr(lowered,"_ltng_ds_")){
        if(src) free(src);
        return Sdup(lowered);
    }
    {
        int num_only=1; const char *q=lowered;
        while(*q){ char c=*q; if(!(isdigit((unsigned char)c)||c==' '||c=='+'||c=='-'||c=='*'||c=='/'||c=='%'||c=='('||c==')'||c=='.'||c=='\t')){ num_only=0; break; } q++; }
        if(num_only && q!=lowered){ if(src) free(src); return Sdup(lowered); }
    }
    /* prefer lowered when src looks like a truncated ternary but lowered is complete */
    if(src && lowered && strchr(src,'?') && !strchr(src,':') && strchr(lowered,'?') && strchr(lowered,':')){
        free(src); return Sdup(lowered);
    }
    /* prefer lowered when src dropped a .length property (parser span truncation) */
    if(src && lowered && strstr(lowered,"__ah->len") && !strstr(src,".length") && !strstr(src,"__ah") && !strstr(lowered,"_ltng_arr_")){
        free(src); return Sdup(lowered);
    }
    return src;
}

/* Evaluate a boxed-array argument wrapper around a lowered call or array var.
 * Native lowers array arguments through nested _ltng_v_array/_ltng_ah_unbox/
 * _ltng_ah_box/_ltng_v_ah wrappers; unwrap only these exact wrappers and keep
 * the interpreter's native V_ARR value. */
static int eval_wrapped_array_arg(R*rt, Env*e, const char *arg, Val *out){
    if(!arg || !out) return 0;
    const char *p=ws(arg);
    static const char *prefixes[]={
        "_ltng_v_array(","_ltng_v_ah(","_ltng_ah_box(","_ltng_ah_unbox(",
        "_ltng_v_from_cstr(","_ltng_v_cstr(","_ltng_ah_pack("
    };
    for(;;){
        const char *w=NULL;
        for(size_t i=0;i<sizeof(prefixes)/sizeof(prefixes[0]);i++){
            size_t wl=strlen(prefixes[i]);
            if(strncmp(p,prefixes[i],wl)==0){ w=p+wl; break; }
        }
        if(!w) break;
        p=ws(w);
    }
    /* By-value array argument: _ltng_ah_new_copy(NAME__ah->d, NAME__ah->len, NAME__ah->cap)
     * Native passes a fresh shallow copy of the array elements to base-param UFCS. */
    if(strncmp(p,"_ltng_ah_new_copy(",18)==0){
        const char *ip=p+18;
        int depth=1; const char *qe=ip;
        while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
        if(depth==0){
            const char *ep=ip;
            const char *id0=ep; while((isalnum((unsigned char)*ep)||*ep=='_') && ep<qe) ep++;
            size_t idn=(size_t)(ep-id0);
            if(idn>4 && idn<256 && (size_t)(qe-ep)>=3 && strncmp(ep,"->d",3)==0){
                char aname[256]; memcpy(aname,id0,idn); aname[idn]=0;
                char *ahsfx=strstr(aname,"__ah"); if(ahsfx) *ahsfx=0;
                ep=ws(ep+3);
                int ok=(*ep==',');
                for(int k=0; ok && k<2; k++){
                    ep=ws(ep+1);
                    const char *f0=ep; while((isalnum((unsigned char)*ep)||*ep=='_') && ep<qe) ep++;
                    if((size_t)(ep-f0)!=idn || strncmp(f0,id0,idn)!=0){ ok=0; break; }
                    const char *want = k==0 ? "->len" : "->cap";
                    size_t wl=strlen(want);
                    if((size_t)(qe-ep)<wl || strncmp(ep,want,wl)!=0){ ok=0; break; }
                    ep=ws(ep+wl);
                    ok=(k==0 ? (*ep==',') : (*ep==0 || *ep==')'));
                }
                if(ok && aname[0]){
                    Bind *b=env_find(e,aname);
                    if(b && b->v.tag==V_ARR && b->v.a){
                        Val cpv=Varr();
                        for(int i=0;i<b->v.a->n;i++) varr_push(&cpv, vcopy(&b->v.a->v[i]));
                        *out=cpv; return 1;
                    }
                }
            }
        }
    }
    size_t plen=strlen(p);
    while(plen>0 && p[plen-1]==')') plen--;
    while(plen>0 && (p[plen-1]==' '||p[plen-1]=='\t')) plen--;
    if(plen==0 || plen>=2048) return 0;
    char inner[2048]; memcpy(inner,p,plen); inner[plen]=0;
    const char *q=ws(inner);
    /* Pure copy (and optional slice) stmt-expr:
     * ({ ... _ltng_ds_new(<src>) ... _ltng_arr_copy ... [_ltng_arr_slice ...] _ltng_ah_pack(__td*,...) ... })
     * Semantically returns a copy (optionally sliced) of <src> array. Safe only when
     * no other mutating helpers are present. */
    if(q[0]=='(' && q[1]=='{' && strstr(q,"_ltng_arr_copy(") && strstr(q,"_ltng_ah_pack(") &&
       !strstr(q,"_ltng_arr_push(") && !strstr(q,"_ltng_arr_sort(") && !strstr(q,"_ltng_arr_reverse(") &&
       !strstr(q,"_ltng_arr_set(") && !strstr(q,"_ltng_arr_filter(") &&
       !strstr(q,"_ltng_arr_map(") && !strstr(q,"_ltng_arr_remove(") && !strstr(q,"_ltng_arr_insert(")){
        const char *ds = strstr(q, "_ltng_ds_new(");
        if(ds){
            const char *ap = ds + strlen("_ltng_ds_new(");
            int depth=0; const char *ae=ap;
            while(*ae){ if(*ae=='(') depth++; else if(*ae==')'){ if(depth==0) break; depth--; } ae++; }
            if(*ae==')' && ae>ap){
                size_t n=(size_t)(ae-ap);
                if(n>0 && n<4096){
                    char tmp2[4096]; memcpy(tmp2,ap,n); tmp2[n]=0;
                    Val srcv; memset(&srcv,0,sizeof(srcv)); int got=0;
                    if(eval_wrapped_array_arg(rt,e,tmp2,&srcv)){ got=1; }
                    else {
                        const char *sq=ws(tmp2);
                        if(strstr(sq,"_ltng_v_null()") && is_direct_lowered_call(sq)){
                            srcv=try_eval_lowered_call(rt,e,sq);
                            if(rt->flow==FL_NONE){ if(srcv.tag==V_STR) varr_ensure_pipe(&srcv); if(srcv.tag==V_ARR) got=1; else vfree(&srcv); }
                            else { vfree(&srcv); rt->flow=FL_NONE; rt->err[0]=0; }
                        }
                    }
                    if(got && srcv.tag==V_ARR){
                        /* optional pure slice: _ltng_arr_slice(__tdX,__tlX,(int)(S),(int)(E),...) */
                        const char *sl = strstr(q, "_ltng_arr_slice(");
                        if(sl){
                            /* parse 3rd and 4th args (start,end) - they are simple ints in this pattern */
                            const char *sp = sl + strlen("_ltng_arr_slice(");
                            /* skip first 2 args: __tdX,__tlX, */
                            int commas=0; int d2=0;
                            while(*sp && commas<2){ if(*sp=='(') d2++; else if(*sp==')') { if(d2==0) break; d2--; } else if(*sp==',' && d2==0) commas++; sp++; }
                            long long sidx=0,eidx=0; int sok=0,eok=0;
                            if(commas==2){
                                char *ep=NULL;
                                sp=ws(sp);
                                while(strncmp(sp,"(int)",5)==0) sp=ws(sp+5);
                                while(strncmp(sp,"(long long)",11)==0) sp=ws(sp+11);
                                if(*sp=='(') { sp++; sp=ws(sp); }
                                sidx=strtoll(sp,&ep,10);
                                if(ep&&ep!=sp){ sok=1; sp=ep; }
                                while(*sp==')') sp++;
                                sp=ws(sp); if(*sp==','){ sp++; sp=ws(sp); }
                                while(strncmp(sp,"(int)",5)==0) sp=ws(sp+5);
                                while(strncmp(sp,"(long long)",11)==0) sp=ws(sp+11);
                                if(*sp=='(') { sp++; sp=ws(sp); }
                                ep=NULL; eidx=strtoll(sp,&ep,10);
                                if(ep&&ep!=sp){ eok=1; }
                            }
                            if(sok && eok && srcv.a){
                                /* Match codegen _ltng_arr_slice: 1-based indices; end is converted
                                 * with same rule as start, then count = end0-start0 (end-exclusive). */
                                long long sln = srcv.a->n;
                                long long s0 = sidx>0 ? sidx-1 : sln + sidx;
                                long long e0 = eidx>0 ? eidx-1 : sln + eidx;
                                if(s0<0) s0=0;
                                if(e0<0) e0=0;
                                if(e0>sln) e0=sln;
                                if(s0>sln) s0=sln;
                                if(s0>e0) s0=e0;
                                long long ncopy = e0-s0;
                                Val sliced=Varr();
                                for(long long i=0; i<ncopy; i++){
                                    long long idx=s0+i;
                                    if(idx<0 || idx>=sln) break;
                                    if(sliced.a->n>=sliced.a->cap){ int nc=sliced.a->cap?sliced.a->cap*2:8; Val*nv=(Val*)realloc(sliced.a->v,nc*sizeof(Val)); if(!nv) break; sliced.a->v=nv; sliced.a->cap=nc; }
                                    sliced.a->v[sliced.a->n++]=vcopy(&srcv.a->v[idx]);
                                }
                                vfree(&srcv);
                                *out=sliced; return 1;
                            }
                            /* couldn't parse slice safely */
                            vfree(&srcv);
                            return 0;
                        }
                        *out=srcv; return 1;
                    }
                }
            }
        }
    }
    if(strstr(q,"_ltng_v_null()")){
        if(!is_direct_lowered_call(q)) return 0;
        Val rv=try_eval_lowered_call(rt,e,q);
        int ok=(rt->flow==FL_NONE);
        if(!ok){ rt->flow=FL_NONE; rt->err[0]=0; vfree(&rv); return 0; }
        if(rv.tag==V_STR) varr_ensure_pipe(&rv);
        if(rv.tag==V_ARR){ *out=rv; return 1; }
        vfree(&rv);
        return 0;
    }
    const char *id0=q; while(isalnum((unsigned char)*id0)||*id0=='_') id0++;
    if(id0>q && *ws(id0)==0){
        char aname[256]={0}; size_t an=(size_t)(id0-q); if(an>=sizeof(aname)) an=sizeof(aname)-1;
        memcpy(aname,q,an); aname[an]=0;
        char *sfx=strstr(aname,"__ah"); if(sfx) *sfx=0;
        Bind *b=env_find(e,aname);
        if(b && (b->v.tag==V_ARR || b->v.tag==V_STR)){
            Val av=vcopy(&b->v); if(av.tag==V_STR) varr_ensure_pipe(&av);
            if(av.tag==V_ARR){ *out=av; return 1; }
            vfree(&av);
        }
    }
    return 0;
}


/* #3B: helpers for synced schema-object snapshots in lowered call expressions */
static int eval_objh_snapshot_simple(Env *e, const char *tmp, Val *outv) {
    if(!tmp || strncmp(ws(tmp), "({", 2) != 0 || !strstr(tmp, "_ltng_objh_new(")) return 0;
    if(strstr(tmp, "__sh")) return 0; /* nested object snapshots handled via fallback */
    Val vobj = Vobj();
    obj_set(&vobj, "\001objh", Vint(1));
    const char *_sp = tmp;
    int _ok = 1;
    while((_sp = strstr(_sp, "_ltng_objh_set(__oh,")) != NULL){
        _sp += strlen("_ltng_objh_set(__oh,");
        if(*_sp != '"'){ _ok=0; break; }
        _sp++;
        const char *_ke = strchr(_sp,'"');
        if(!_ke){ _ok=0; break; }
        char _key[256]={0}; size_t _kl=(size_t)(_ke-_sp); if(_kl>=sizeof(_key)) _kl=sizeof(_key)-1;
        memcpy(_key,_sp,_kl); _key[_kl]=0;
        const char *_vp = _ke+1;
        if(*_vp==',') _vp++;
        while(*_vp==' ') _vp++;
        Val _fv = Vnull();
        if(*_vp=='"'){
            _vp++; const char *_ve=_vp; while(*_ve && *_ve!='"'){ if(*_ve=='\\'&&_ve[1]) _ve++; _ve++; }
            char _val[1024]={0}; size_t _vl=0; const char *_r=_vp;
            while(_r<_ve && _vl<sizeof(_val)-1){ if(*_r=='\\'&&_r[1]){ _r++; _val[_vl++]=*_r++; } else _val[_vl++]=*_r++; }
            _val[_vl]=0; _fv = Vstr(_val); _sp = _ve;
        } else {
            const char *_ve = _vp; int _pd=0;
            while(*_ve){ if(*_ve=='(') _pd++; else if(*_ve==')'){ if(_pd==0) break; _pd--; } else if(*_ve==',' && _pd==0) break; _ve++; }
            char _vexpr[1024]={0}; size_t _vl=(size_t)(_ve-_vp); if(_vl>=sizeof(_vexpr)) _vl=sizeof(_vexpr)-1;
            memcpy(_vexpr,_vp,_vl); _vexpr[_vl]=0;
            while(_vl>0 && (_vexpr[_vl-1]==' '||_vexpr[_vl-1]=='\t')) _vexpr[--_vl]=0;
            char _vname[256]={0};
            char *_qmark=strchr(_vexpr,'?');
            if(_qmark){ size_t _nl=(size_t)(_qmark-_vexpr); if(_nl>=sizeof(_vname)) _nl=sizeof(_vname)-1; memcpy(_vname,_vexpr,_nl); _vname[_nl]=0; }
            else { strncpy(_vname,_vexpr,sizeof(_vname)-1); }
            char *_vn=_vname; while(*_vn==' ') _vn++;
            char *_en=_vn+strlen(_vn); while(_en>_vn && (_en[-1]==' '||_en[-1]=='\t')) *--_en=0;
            if(_vn[0]){
                Bind *_vb = env_find(e, _vn);
                if(_vb) _fv = vcopy(&_vb->v);
                else { _ok=0; vfree(&_fv); break; }
            }
            _sp = _ve;
        }
        obj_set(&vobj, _key, _fv);
    }
    if(_ok){ *outv = vobj; return 1; }
    vfree(&vobj);
    return 0;
}

static void sync_obj_to_flat_env(Env *e, const char *root, ObjSchema *sc, Val *vobj) {
    if(!root || !sc || !vobj || vobj->tag != V_OBJ) return;
    for(int fi=0; fi<sc->count; fi++){
        char *fvname = obj_resolve_field_alloc((char*)root, sc->fields[fi].name);
        if(sc->fields[fi].type == TYPE_OBJECT){
            ObjSchema *sub = obj_lookup(fvname);
            Val *subv = obj_get_ref(vobj, sc->fields[fi].name);
            if(sub && subv && subv->tag==V_OBJ){
                for(int si=0; si<sub->count; si++){
                    char *sfname = obj_resolve_field_alloc(fvname, sub->fields[si].name);
                    Val *sv = obj_get_ref(subv, sub->fields[si].name);
                    if(sv){ char *ss=vtos(sv); env_set(e, sfname, Vstr(ss?ss:"")); free(ss); }
                    free(sfname);
                }
            }
        } else {
            Val *fv = obj_get_ref(vobj, sc->fields[fi].name);
            if(fv){ char *ss=vtos(fv); env_set(e, fvname, Vstr(ss?ss:"")); free(ss); }
        }
        free(fvname);
    }
}

static struct { char name[32]; Val v; } g_sync_os_vals[16];
static int g_sync_os_count = 0;

static Val try_eval_synced_cexpr(R *rt, Env *e, const char *expr) {
    const char *p = ws(expr);
    if(strncmp(p, "({", 2) != 0) { rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"not synced cexpr"); return Vnull(); }
    struct { char hname[32]; char root[256]; Val v; } loc[16];
    int nloc = 0;
    for(int i=0;i<16;i++) loc[i].v = Vnull();
    p += 2;
    for(;;) {
        p = ws(p);
        while(*p == '/') {
            const char *ce = strstr(p, "*/");
            if(!ce) { for(int i=0;i<nloc;i++) vfree(&loc[i].v); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"bad comment in synced cexpr"); return Vnull(); }
            if(strncmp(p, "/*ltngsync:", 11) == 0 && nloc < 16) {
                const char *rs = p + 11; const char *re = strstr(rs, "*/");
                if(re && re > rs) {
                    size_t rl = (size_t)(re - rs); if(rl >= sizeof(loc[nloc].root)) rl = sizeof(loc[nloc].root)-1;
                    memcpy(loc[nloc].root, rs, rl); loc[nloc].root[rl] = 0;
                }
            }
            p = ce + 2;
            p = ws(p);
        }
        if(strncmp(p, "LtngValue __cr=", 15) == 0) { p += 15; break; }
        if(strncmp(p, "_ltng_objh *__os", 16) != 0 || nloc >= 16) {
            for(int i=0;i<nloc;i++) vfree(&loc[i].v);
            rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unparsed synced cexpr prelude"); return Vnull();
        }
        const char *eq = strchr(p, '=');
        if(!eq) { for(int i=0;i<nloc;i++) vfree(&loc[i].v); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"no eq in synced decl"); return Vnull(); }
        {
            const char *ns = strstr(p, "__os");
            if(!ns || ns > eq) { for(int i=0;i<nloc;i++) vfree(&loc[i].v); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"bad os name in synced decl"); return Vnull(); }
            const char *ne = eq; while(ne>ns && ne[-1]==' ') ne--;
            size_t nl = (size_t)(ne-ns); if(nl>=sizeof(loc[0].hname)) nl=sizeof(loc[0].hname)-1;
            memcpy(loc[nloc].hname, ns, nl); loc[nloc].hname[nl]=0;
        }
        const char *sn = strstr(eq, "({");
        if(!sn) { for(int i=0;i<nloc;i++) vfree(&loc[i].v); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"no snapshot in synced decl"); return Vnull(); }
        int depth = 0; const char *se = sn;
        while(*se) {
            if(*se == '(') depth++;
            else if(*se == ')') { depth--; if(depth == 0) { se++; break; } }
            se++;
        }
        {
            char snap[8192]; size_t sl = (size_t)(se - sn);
            if(sl >= sizeof(snap)) sl = sizeof(snap)-1;
            memcpy(snap, sn, sl); snap[sl] = 0;
            if(!eval_objh_snapshot_simple(e, snap, &loc[nloc].v)) {
                for(int i=0;i<=nloc;i++) vfree(&loc[i].v);
                rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported snapshot in synced cexpr"); return Vnull();
            }
        }
        nloc++;
        /* advance to next decl or LtngValue */
        const char *nx = strstr(se, "LtngValue __cr=");
        const char *nd = strstr(se, "/*ltngsync:");
        const char *endp = NULL;
        if(nx && nd) endp = (nx < nd) ? nx : nd;
        else endp = nx ? nx : nd;
        if(!endp) { for(int i=0;i<nloc;i++) vfree(&loc[i].v); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"no call in synced cexpr"); return Vnull(); }
        p = endp;
        if(strncmp(p, "LtngValue __cr=", 15) == 0) { p += 15; break; }
    }
    /* inner call string up to top-level ';' */
    const char *ce = p; int cd = 0;
    while(*ce) {
        if(*ce == '(') cd++;
        else if(*ce == ')') cd--;
        else if(*ce == ';' && cd == 0) break;
        ce++;
    }
    if(*ce != ';') { for(int i=0;i<nloc;i++) vfree(&loc[i].v); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unterminated synced inner call"); return Vnull(); }
    char callbuf[16384]; size_t cl = (size_t)(ce - p); if(cl >= sizeof(callbuf)) cl = sizeof(callbuf)-1;
    memcpy(callbuf, p, cl); callbuf[cl] = 0;
    int saved_n = g_sync_os_count;
    int k = 0;
    for(int i=0;i<nloc && k<16;i++) {
        if(saved_n + k < 16) {
            snprintf(g_sync_os_vals[saved_n + k].name, sizeof(g_sync_os_vals[0].name), "%s", loc[i].hname);
            g_sync_os_vals[saved_n + k].v = loc[i].v; /* move ownership */
            loc[i].v = Vnull();
            k++;
        }
    }
    g_sync_os_count = saved_n + k;
    Val r = try_eval_lowered_call(rt, e, callbuf);
    int nflow = rt->flow;
    g_sync_os_count = saved_n;
    if(nflow == FL_NONE || nflow == FL_RET) {
        for(int i=0;i<k;i++) {
            /* find matching root */
            for(int j=0;j<nloc;j++) {
                if(strcmp(loc[j].hname, g_sync_os_vals[saved_n+i].name) == 0 && loc[j].root[0]) {
                    ObjSchema *sc = obj_lookup(loc[j].root);
                    sync_obj_to_flat_env(e, loc[j].root, sc, &g_sync_os_vals[saved_n+i].v);
                    break;
                }
            }
        }
    }
    for(int i=0;i<k;i++) vfree(&g_sync_os_vals[saved_n+i].v);
    for(int i=0;i<nloc;i++) vfree(&loc[i].v);
    return r;
}

static Val try_eval_lowered_call(R*rt, Env*e, const char *lowered){
    if(!lowered) { rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered call: null"); return Vnull(); }
    const char *p = lowered;
    {
        const char *_tp = ws(p);
        if(strncmp(_tp, "({", 2) == 0 && strstr(_tp, "LtngValue __cr=") && strstr(_tp, "/*ltngsync:"))
            return try_eval_synced_cexpr(rt, e, _tp);
    }
    /* unwrap outer wrappers like _ltng_v_cstr(...), _ltng_v_box_ret(...), _ltng_v_intstr(...) */
    for(;;){
        if(strncmp(p,"_ltng_v_",8)==0){
            const char *q = strchr(p,'(');
            if(!q) { rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered call: no paren"); return Vnull(); }
            p = q+1;
            p = ws(p);
            if(strncmp(p,"_ltng_arena_push(",17)==0){ p += 17; p=ws(p); continue; }
            if(strncmp(p,"_ltng_v_cstr(",13)==0 || strncmp(p,"_ltng_v_numstr(",15)==0 || strncmp(p,"_ltng_v_intstr(",15)==0 ||
               strncmp(p,"_ltng_v_string(",15)==0 || strncmp(p,"_ltng_v_box_ret(",16)==0 || strncmp(p,"_ltng_v_from_cstr(",18)==0 ||
               strncmp(p,"_ltng_v_from_cstr_dyn(",22)==0 || strncmp(p,"_ltng_v_ah(",11)==0) continue;
            break;
        }
        if(strncmp(p,"_ltng_ah_box(",13)==0){ p += 13; p=ws(p); continue; }
        if(strncmp(p,"_ltng_arena_push(",17)==0){ p += 17; p=ws(p); continue; }
        break;
    }
    /* locate fname(_ltng_v_null(), ... ) */
    const char *marker = strstr(p, "_ltng_v_null()");
    if(!marker){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered call: no marker"); return Vnull(); }
    /* backtrack from marker to '(' and then function name */
    const char *lp = marker;
    while(lp>p && lp[-1]==' ') lp--;
    if(lp<=p || lp[-1] != '('){ /* maybe marker not in call position */ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered call: bad marker"); return Vnull(); }
    const char *fnend = lp-1;
    const char *fnstart = fnend;
    while(fnstart>p && (isalnum((unsigned char)fnstart[-1])||fnstart[-1]=='_')) fnstart--;
    size_t fnlen = (size_t)(fnend-fnstart);
    if(fnlen==0 || fnlen>=128) { rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered call: bad name"); return Vnull(); }
    char fname[128]; memcpy(fname,fnstart,fnlen); fname[fnlen]=0;
    /* indirect call */
    if(strcmp(fname,"__ltng_call_indirect")==0){
        Val rv=Vnull(); ASTNode *cfn=NULL;
        int irc=try_eval_indirect_call_expr(rt,e,lowered,&rv,&cfn);
        if(irc==1){ box_like_native(&rv, fn_return_hint(cfn)); return rv; }
        if(irc<0) return Vnull();
        vfree(&rv); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported indirect call"); return Vnull();
    }
    /* allow selected runtime helpers needed by lowered object access */
    if(strcmp(fname,"_ltng_objh_field")==0 ||
       strcmp(fname,"_ltng_v_cstr")==0 || strcmp(fname,"_ltng_v_numstr")==0 || strcmp(fname,"_ltng_v_intstr")==0 ||
       strcmp(fname,"_ltng_v_from_cstr")==0 || strcmp(fname,"_ltng_v_from_cstr_dyn")==0 || strcmp(fname,"_ltng_v_string")==0){
        /* fall through to normal arg parsing + call dispatch */
    } else if(strncmp(fname,"_ltng_",6)==0){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered call: internal %s", fname); return Vnull(); }
    /* only accept if this call is the top-level expression we were given */
    if(ws(p) != fnstart){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered call: not top-level"); return Vnull(); }
    const char *p2 = marker; /* points at _ltng_v_null() */
    p2 += 14; p2=ws(p2);
    /* skip , line, col */
    int call_line=0, call_col=0;
    if(*p2==','){
        p2++; char *le=NULL; long lv=strtol(p2,&le,10); if(le&&le!=p2) call_line=(int)lv; p2=ws(le);
        if(*p2==','){ p2++; char *ce=NULL; long cv=strtol(p2,&ce,10); if(ce&&ce!=p2) call_col=(int)cv; p2=ws(ce); }
    }
    Val args[32]; int argc=0;
    const char *sync_name[32]; ObjSchema *sync_sc[32];
    for(int _zi=0;_zi<32;_zi++){ sync_name[_zi]=NULL; sync_sc[_zi]=NULL; }
    while(*p2 && *p2!=')' && argc<32){
        p2=ws(p2);
        if(*p2==','){ p2++; continue; }
        if(*p2==')') break;
        /* #3B: synced snapshot handle args (__osN) resolved via active sync table */
        if(g_sync_os_count > 0){
            const char *_lp = strchr(p2, '(');
            if(_lp){
                int _pd=0; const char *_qe=_lp;
                while(*_qe){ if(*_qe=='(') _pd++; else if(*_qe==')'){ _pd--; if(_pd==0){ _qe++; break; } } _qe++; }
                const char *_bx = strstr(p2, "_ltng_objh_box(");
                int _found = 0;
                if(_bx && _bx < _qe){
                    const char *_hn = _bx + strlen("_ltng_objh_box("); while(*_hn==' ') _hn++;
                    const char *_he = _hn; while(isalnum((unsigned char)*_he) || *_he=='_') _he++;
                    char _hbuf[32]; size_t _hl=(size_t)(_he-_hn); if(_hl>=sizeof(_hbuf)) _hl=sizeof(_hbuf)-1;
                    memcpy(_hbuf,_hn,_hl); _hbuf[_hl]=0;
                    for(int _si=g_sync_os_count-1;_si>=0;_si--){
                        if(strcmp(g_sync_os_vals[_si].name, _hbuf)==0){
                            if(argc<32){ args[argc++]=vcopy(&g_sync_os_vals[_si].v); _found=1; }
                            break;
                        }
                    }
                }
                if(_found){ p2=_qe; continue; }
            }
        }
        /* parse common arg wrappers */
        if(strncmp(p2,"_ltng_v_int(",12)==0){
            const char *q=p2+12;
            for(;;){ if(strncmp(q,"(long long)",11)==0){ q+=11; continue; } if(strncmp(q,"(int)",5)==0){ q+=5; continue; } if(strncmp(q,"(long)",6)==0){ q+=6; continue; } if(*q==' '){ q++; continue; } break; }
            char *endp=NULL; long long v=strtoll(q,&endp,10);
            if(endp && endp!=q){
                q=endp; while(*q==')') q++;
                p2=q; args[argc++]=Vint(v); continue;
            }
            /* atoll/atoi(x ? x : "0") or atoll(x) */
            if(strncmp(q,"atoll(",6)==0 || strncmp(q,"atoi(",5)==0){
                const char *qq = q + ((q[0]=='a'&&q[1]=='t'&&q[2]=='o'&&q[3]=='l')?6:5);
                qq=ws(qq);
                const char *id0=qq; while(isalnum((unsigned char)*qq)||*qq=='_') qq++;
                if(qq>id0){
                    char vname[256]; size_t vnlen=(size_t)(qq-id0); if(vnlen>=sizeof(vname)) vnlen=sizeof(vname)-1;
                    memcpy(vname,id0,vnlen); vname[vnlen]=0;
                    const char *after = ws(qq);
                    if(*after==')'){
                        /* skip to wrapper end */
                        int depth=1; const char *qe=p2+12;
                        while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
                        if(*qe==')' && only_closers(after+1,qe)){ qe++; Bind *b=env_find(e,vname); args[argc++]=Vint(b?vtoi(&b->v):0); p2=qe; continue; }
                    }
                }
            }
            /* fallback: eval inner expr */
            {
                int depth=1; const char *qe=p2+12;
                while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
                if(*qe==')'){
                    char tmp[1024]; size_t n=(size_t)(qe-(p2+12)); if(n>=sizeof(tmp)) n=sizeof(tmp)-1; memcpy(tmp,p2+12,n); tmp[n]=0;
                    const char *ep=tmp; Val iv=eval_expr_p(rt,e,&ep);
                    if(rt->flow==FL_NONE){ p2=qe+1; args[argc++]=Vint(vtoi(&iv)); vfree(&iv); continue; }
                    vfree(&iv); CLEAR_PARSE_FAIL(rt,args,argc);
                }
            }
        }
        if(strncmp(p2,"_ltng_v_num(",12)==0 || strncmp(p2,"_ltng_v_float(",14)==0){
            const char *q = (strncmp(p2,"_ltng_v_num(",12)==0)?p2+12:p2+14;
            for(;;){ if(strncmp(q,"(double)",8)==0){ q+=8; continue; } if(strncmp(q,"(int)",5)==0){ q+=5; continue; } if(strncmp(q,"(long)",6)==0){ q+=6; continue; } if(*q==' '){ q++; continue; } break; }
            char *endp=NULL; double v=strtod(q,&endp);
            if(endp && endp!=q){
                q=endp; while(*q==')') q++;
                p2=q; args[argc++]=Vfloat(v); continue;
            }
            if(strncmp(q,"atof(",5)==0 || strncmp(q,"atoll(",6)==0 || strncmp(q,"atoi(",5)==0){
                const char *qq = q + ((strncmp(q,"atoll(",6)==0)?6:5);
                qq=ws(qq);
                const char *id0=qq; while(isalnum((unsigned char)*qq)||*qq=='_') qq++;
                if(qq>id0){
                    char vname[256]; size_t vnlen=(size_t)(qq-id0); if(vnlen>=sizeof(vname)) vnlen=sizeof(vname)-1;
                    memcpy(vname,id0,vnlen); vname[vnlen]=0;
                    const char *after = ws(qq);
                    if(*after==')'){
                        int depth=1; const char *qe=(strncmp(p2,"_ltng_v_num(",12)==0)?p2+12:p2+14;
                        while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
                        if(*qe==')' && only_closers(after+1,qe)){ qe++; Bind *b=env_find(e,vname); args[argc++]=Vfloat(b?vton(&b->v):0.0); p2=qe; continue; }
                    }
                }
            }
            {
                int depth=1; const char *qe=(strncmp(p2,"_ltng_v_num(",12)==0)?p2+12:p2+14;
                while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
                if(*qe==')'){
                    char tmp[1024]; size_t n=(size_t)(qe-((strncmp(p2,"_ltng_v_num(",12)==0)?p2+12:p2+14)); if(n>=sizeof(tmp)) n=sizeof(tmp)-1; memcpy(tmp,(strncmp(p2,"_ltng_v_num(",12)==0)?p2+12:p2+14,n); tmp[n]=0;
                    const char *ep=tmp; Val fv=eval_expr_p(rt,e,&ep);
                    if(rt->flow==FL_NONE){ p2=qe+1; args[argc++]=Vfloat(vton(&fv)); vfree(&fv); continue; }
                    vfree(&fv); CLEAR_PARSE_FAIL(rt,args,argc);
                }
            }
        }
        if(strncmp(p2,"_ltng_v_bool(1)",15)==0){ p2+=15; args[argc++]=Vbool(1); continue; }
        if(strncmp(p2,"_ltng_v_bool(0)",15)==0){ p2+=15; args[argc++]=Vbool(0); continue; }
        if(strncmp(p2,"_ltng_v_null()",14)==0){ p2+=14; args[argc++]=Vnull(); continue; }
        if(strncmp(p2,"_ltng_v_bool(",13)==0){
            const char *inner=p2+13; inner=ws(inner);
            if(*inner=='1'){ p2=inner+1; if(*p2==')') p2++; args[argc++]=Vbool(1); continue; }
            if(*inner=='0'){ p2=inner+1; if(*p2==')') p2++; args[argc++]=Vbool(0); continue; }
            /* strcmp(x,"true")==0 || strcmp(x,"1")==0 */
            if(strncmp(inner,"(strcmp(",8)==0){
                const char *qq=inner+8;
                const char *id0=qq; while(isalnum((unsigned char)*qq)||*qq=='_') qq++;
                if(qq>id0){
                    char vname[256]; size_t vnlen=(size_t)(qq-id0); if(vnlen>=sizeof(vname)) vnlen=sizeof(vname)-1;
                    memcpy(vname,id0,vnlen); vname[vnlen]=0;
                    int depth=1; const char *qe=p2+13; while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
                    if(*qe==')'){ qe++; Bind *b=env_find(e,vname); args[argc++]=Vbool(b?vtruth(&b->v):0); p2=qe; continue; }
                }
            }
            int depth=1; const char *qe=p2+13; while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
            if(*qe==')'){
                char tmp[1024]; size_t n=(size_t)(qe-(p2+13)); if(n>=sizeof(tmp)) n=sizeof(tmp)-1; memcpy(tmp,p2+13,n); tmp[n]=0;
                const char *ep=tmp; Val bv=eval_expr_p(rt,e,&ep);
                if(rt->flow==FL_NONE){ p2=qe+1; args[argc++]=Vbool(vtruth(&bv)); vfree(&bv); continue; }
                vfree(&bv); CLEAR_PARSE_FAIL(rt,args,argc);
            }
        }
        if(strncmp(p2,"_ltng_v_bool(",13)==0){
            const char *q=p2+13; q=ws(q);
            if(strncmp(q,"1)",2)==0){ p2=q+2; args[argc++]=Vbool(1); continue; }
            if(strncmp(q,"0)",2)==0){ p2=q+2; args[argc++]=Vbool(0); continue; }
            int depth=1; const char *qe=p2+13;
            while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
            if(*qe==')'){
                char tmp[1024]; size_t n=(size_t)(qe-(p2+13)); if(n>=sizeof(tmp)) n=sizeof(tmp)-1; memcpy(tmp,p2+13,n); tmp[n]=0;
                const char *ep=tmp; Val bv=eval_expr_p(rt,e,&ep);
                if(rt->flow==FL_NONE){ p2=qe+1; args[argc++]=Vbool(vtruth(&bv)); vfree(&bv); continue; }
                vfree(&bv); CLEAR_PARSE_FAIL(rt,args,argc);
            }
        }
        /* array passed as _ltng_v_array(_ltng_ah_unbox(_ltng_ah_pack(name__ah->d,...))) */
        if(strncmp(p2,"_ltng_v_array(",14)==0 && strstr(p2,"_ltng_ah_pack(")){
            const char *ap = strstr(p2,"_ltng_ah_pack(") + strlen("_ltng_ah_pack(");
            ap=ws(ap);
            const char *id0=ap; while(isalnum((unsigned char)*ap)||*ap=='_') ap++;
            char aname[256]={0}; size_t an=(size_t)(ap-id0); if(an<sizeof(aname)){ memcpy(aname,id0,an); aname[an]=0; }
            char *sfx=strstr(aname,"__ah"); if(sfx) *sfx=0;
            int depth=0; const char *qe=p2;
            while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0){ qe++; break; } } qe++; }
            if(qe>p2){
                Bind *b=env_find(e,aname);
                if(b && (b->v.tag==V_ARR || b->v.tag==V_STR)){
                    Val av=vcopy(&b->v); if(av.tag==V_STR) varr_ensure_pipe(&av);
                    args[argc++]=av; p2=qe; continue;
                }
            }
        }
        /* array passed as _ltng_v_from_cstr(_ltng_ah_pack(name__ah->d,...)) */
        if((strncmp(p2,"_ltng_v_from_cstr(",18)==0 || strncmp(p2,"_ltng_v_cstr(",13)==0 || strncmp(p2,"_ltng_v_from_cstr_dyn(",22)==0) && strstr(p2,"_ltng_ah_pack(")){
            const char *ap = strstr(p2,"_ltng_ah_pack(");
            if(ap){
                const char *ap2 = ap + strlen("_ltng_ah_pack(");
                ap2=ws(ap2);
                const char *id0=ap2; while(isalnum((unsigned char)*ap2)||*ap2=='_') ap2++;
                char aname[256]={0}; size_t an=(size_t)(ap2-id0); if(an<sizeof(aname)){ memcpy(aname,id0,an); aname[an]=0; }
                char *sfx=strstr(aname,"__ah"); if(sfx) *sfx=0;
                /* find end of the outer wrapper */
                int depth=0; const char *qe=p2;
                while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0){ qe++; break; } } qe++; }
                if(qe>p2){
                    Bind *b=env_find(e,aname);
                    if(b && b->v.tag==V_ARR){ args[argc++]=vcopy(&b->v); p2=qe; continue; }
                    if(b && b->v.tag==V_STR){ args[argc++]=vcopy(&b->v); p2=qe; continue; }
                }
            }
        }
        if(strncmp(p2,"_ltng_v_string(",15)==0){
            const char *inner=p2+15; inner=ws(inner);
            if(*inner=='"'){
                char buf[1024]; size_t bi=0; inner++;
                while(*inner && *inner!='"' && bi+1<sizeof(buf)){
                    if(*inner=='\\' && inner[1]){ inner++; char c=*inner++; if(c=='n') buf[bi++]='\n'; else if(c=='t') buf[bi++]='\t'; else if(c=='"') buf[bi++]='"'; else if(c=='\\') buf[bi++]='\\'; else { buf[bi++]=c; } }
                    else buf[bi++]=*inner++;
                }
                if(*inner=='"') inner++;
                buf[bi]=0;
                inner=ws(inner); if(*inner==')'){ inner++; args[argc++]=Vstr(buf); p2=inner; continue; }
            }
            /* simple ident or ident ? ident : "" */
            const char *id0=inner; const char *q=inner;
            while(isalnum((unsigned char)*q)||*q=='_') q++;
            if(q>id0){
                char vname[256]; size_t vnlen=(size_t)(q-id0); if(vnlen>=sizeof(vname)) vnlen=sizeof(vname)-1;
                memcpy(vname,id0,vnlen); vname[vnlen]=0;
                const char *q2=ws(q);
                if(*q2==')'){
                    Bind *b=env_find(e,vname); args[argc++]=b?vcopy(&b->v):Vstr(""); p2=q2+1; continue;
                }
                if(*q2=='?'){
                    int depth=1; const char *qe=inner;
                    while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
                    if(*qe==')'){ qe++; Bind *b=env_find(e,vname); args[argc++]=b?vcopy(&b->v):Vstr(""); p2=qe; continue; }
                }
            }
        }
        if(strncmp(p2,"_ltng_v_from_cstr_dyn(",22)==0 || strncmp(p2,"_ltng_v_from_cstr(",18)==0){
            const char *q = (strncmp(p2,"_ltng_v_from_cstr_dyn(",22)==0) ? p2+22 : p2+18;
            q=ws(q);
            /* stmt-expr returning a value */
            if(q[0]=='(' && q[1]=='{'){
                int depth=0; const char *qe=q;
                while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0){ qe++; break; } } qe++; }
                if(qe>q){
                    size_t n=(size_t)(qe-q);
                    char *tmp=(char*)malloc(n+1);
                    if(tmp){
                        memcpy(tmp,q,n); tmp[n]=0;
                        Val sv=Vnull();
                        if(eval_stmt_expr_value(rt,e,tmp,&sv)){
                            free(tmp);
                            q=ws(qe); if(*q==')') q++;
                            args[argc++]=sv; p2=q; continue;
                        }
                        free(tmp);
                        if(rt->flow==FL_ERR){ CLEAR_PARSE_FAIL(rt,args,argc); }
                        rt->flow=FL_NONE; rt->err[0]=0;
                    }
                }
            }
            /* _ltng_ad((double)(N)) or _ltng_ds_new("...") */
            if(strncmp(q,"_ltng_ds_new(",13)==0){
                const char *qq=q+13; qq=ws(qq);
                if(*qq=='"'){
                    char buf[1024]; size_t bi=0; qq++;
                    while(*qq && *qq!='"' && bi+1<sizeof(buf)){
                        if(*qq=='\\' && qq[1]){ qq++; char c=*qq++; if(c=='n') buf[bi++]='\n'; else if(c=='t') buf[bi++]='\t'; else if(c=='"') buf[bi++]='"'; else if(c=='\\') buf[bi++]='\\'; else { buf[bi++]=c; } }
                        else buf[bi++]=*qq++;
                    }
                    if(*qq=='"') qq++;
                    buf[bi]=0;
                    qq=ws(qq); if(*qq==')') qq++; qq=ws(qq); if(*qq==')'){ qq++; args[argc++]=Vstr(buf); p2=qq; continue; }
                }
            }
            if(strncmp(q,"_ltng_ad((double)(",18)==0){
                const char *qq=q+18; char *endp=NULL; double v=strtod(qq,&endp);
                if(endp && endp!=qq){ qq=endp; while(*qq==')') qq++; if(*qq==')'){ qq++; args[argc++]=Vfloat(v); p2=qq; continue; } }
            }
            /* string literal */
            if(*q=='"'){
                char buf[1024]; size_t bi=0; q++;
                while(*q && *q!='"' && bi+1<sizeof(buf)){
                    if(*q=='\\' && q[1]){ q++; char c=*q++; if(c=='n') buf[bi++]='\n'; else if(c=='t') buf[bi++]='\t'; else if(c=='"') buf[bi++]='"'; else if(c=='\\') buf[bi++]='\\'; else { buf[bi++]=c; } }
                    else buf[bi++]=*q++;
                }
                if(*q=='"') q++;
                buf[bi]=0;
                q=ws(q);
                if(*q==')'){ q++; args[argc++]=Vstr(buf); p2=q; continue; }
            }
            /* simple ident or ident ? ident : ... */
            const char *id0=q; while(isalnum((unsigned char)*q)||*q=='_') q++;
            if(q>id0){
                char vname[256]; size_t vnlen=(size_t)(q-id0); if(vnlen>=sizeof(vname)) vnlen=sizeof(vname)-1;
                memcpy(vname,id0,vnlen); vname[vnlen]=0;
                const char *q2=ws(q);
                if(*q2=='?'){
                    /* pattern: x ? x : "0" */
                    const char *q3=q2+1; q3=ws(q3);
                    const char *id1=q3; while(isalnum((unsigned char)*id1)||*id1=='_') q3++;
                    if(q3>id1 && strncmp(id1,vname,vnlen)==0 && (size_t)(q3-id1)==vnlen){
                        int depth=1; const char *qq=q;
                        while(*qq && depth>0){ if(*qq=='(') depth++; else if(*qq==')'){ depth--; if(depth==0) break; } qq++; }
                        if(*qq==')'){
                            qq++;
                            Bind *b = env_find(e,vname);
                            args[argc++] = b?vcopy(&b->v):Vnull();
                            p2=qq;
                            continue;
                        }
                    }
                }
                q=q2;
                if(*q==')'){
                    q++;
                    Bind *b = env_find(e,vname);
                    args[argc++] = b?vcopy(&b->v):Vnull();
                    p2=q;
                    continue;
                }
            }
            /* fallback: eval inner expr */
            {
                int depth=1; const char *qe=q; /* q may have moved; use start of inner */
                const char *inner_start = (strncmp(p2,"_ltng_v_from_cstr_dyn(",22)==0) ? p2+22 : p2+18;
                qe=inner_start;
                while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
                if(*qe==')'){
                    char tmp[1024]; size_t n=(size_t)(qe-inner_start); if(n>=sizeof(tmp)) n=sizeof(tmp)-1; memcpy(tmp,inner_start,n); tmp[n]=0;
                    const char *ep=tmp; Val sv=eval_expr_p(rt,e,&ep);
                    if(rt->flow==FL_NONE){
                        p2=qe+1;
                        /* Preserve typed values. Stringifying here breaks numeric/bool
                         * returns (e.g. nested calls where v_from_cstr wraps a call result). */
                        args[argc++]=sv; continue;
                    }
                    vfree(&sv); CLEAR_PARSE_FAIL(rt,args,argc);
                }
            }
        }
        /* generic fallback: try to eval whole arg expression */
        if(strncmp(p2,"_ltng_v_",8)==0 || strncmp(p2,"_ltng_",6)==0 || isalpha((unsigned char)*p2) || *p2=='_' || *p2=='(' || *p2=='"' || *p2=='-' || isdigit((unsigned char)*p2)){
            int depth=0; const char *qe=p2;
            while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ if(depth==0) break; depth--; } else if(*qe==',' && depth==0) break; qe++; }
            char tmp[2048]; size_t n=(size_t)(qe-p2); if(n>0 && n<sizeof(tmp)){
                memcpy(tmp,p2,n); tmp[n]=0;
                Val av = Vnull();
                if(strncmp(tmp,"_ltng_v_array(",14)==0 || strncmp(tmp,"_ltng_v_ah(",11)==0 ||
                   strncmp(tmp,"_ltng_ah_box(",13)==0 || strncmp(tmp,"_ltng_ah_unbox(",15)==0){
                    if(eval_wrapped_array_arg(rt,e,tmp,&av)){ p2=qe; args[argc++]=av; continue; }
                    rt->flow=FL_NONE; rt->err[0]=0;
                }
                if(strstr(tmp,"_ltng_v_null()")){
                    av = try_eval_lowered_call(rt,e,tmp);
                    if(rt->flow!=FL_UNSUP){ p2=qe; args[argc++]=av; continue; }
                    rt->flow=FL_NONE; rt->err[0]=0; vfree(&av); av=Vnull();
                    /* contains lowered call but can't unwrap safely */
                    for(int i=0;i<argc;i++) vfree(&args[i]);
                    rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered call args: %s", fname); return Vnull();
                }
                /* closure value with C cap-box ABI */
                if(strstr(tmp, "_ltng_cap_mkbox(&") && strstr(tmp, "_ltng_add_sn(")){
                    const char *fnm = strstr(tmp, "_ltng_add_sn(\"");
                    if(fnm){
                        fnm += strlen("_ltng_add_sn(\"");
                        const char *fnme = strchr(fnm,'"');
                        char _fname2[256]={0};
                        size_t fnl=fnme?(size_t)(fnme-fnm):0; if(fnme && fnl<sizeof(_fname2)){ memcpy(_fname2,fnm,fnl); _fname2[fnl]=0; }
                        if(_fname2[0]){
                            char cbuf[1024]; size_t cpos=0;
                            cpos += snprintf(cbuf+cpos, sizeof(cbuf)-cpos, "%s\001", _fname2);
                            const char *cm = tmp;
                            int okcap=1; int ncap=0;
                            while((cm = strstr(cm, "_ltng_cap_mkbox(&")) != NULL){
                                cm += strlen("_ltng_cap_mkbox(&");
                                char vn[256]={0}; size_t ni=0; while(cm[ni] && cm[ni]!=')' && ni+1<sizeof(vn)){ vn[ni]=cm[ni]; ni++; } vn[ni]=0;
                                Bind *vb = env_find(e,vn);
                                if(!vb){ okcap=0; break; }
                                if(vb->cap_box < 0){ char *sv=vtos(&vb->v); vb->cap_box = cap_box_new(sv); free(sv); }
                                if(vb->cap_box < 0){ okcap=0; break; }
                                size_t room = (cpos < sizeof(cbuf)) ? sizeof(cbuf)-cpos : 0;
                                int wn = snprintf(cbuf+cpos, room, "%s\003%d\001", vn, vb->cap_box);
                                if(wn < 0 || (size_t)wn >= room){ okcap=0; break; }
                                cpos += (size_t)wn; ncap++;
                            }
                            if(okcap && ncap>0){ p2=qe; args[argc++]=Vstr(cbuf); continue; }
                        }
                    }
                }
                /* direct cap-box arg */
                if(strstr(tmp, "_ltng_cap_mkbox(&") && !strstr(tmp, "_ltng_add_sn(")){
                    const char *cm = strstr(tmp, "_ltng_cap_mkbox(&");
                    cm += strlen("_ltng_cap_mkbox(&");
                    char vn[256]={0}; size_t ni=0; while(cm[ni] && cm[ni]!=')' && ni+1<sizeof(vn)){ vn[ni]=cm[ni]; ni++; } vn[ni]=0;
                    Bind *vb = env_find(e,vn);
                    if(vb){
                        if(vb->cap_box < 0){ char *sv=vtos(&vb->v); vb->cap_box = cap_box_new(sv); free(sv); }
                        if(vb->cap_box >= 0){
                            char buf[64]; snprintf(buf,sizeof(buf),"__ltng_capbox:%d", vb->cap_box);
                            p2=qe; args[argc++]=Vstr(buf); continue;
                        }
                    }
                }
                if(strncmp(ws(tmp),"({",2)==0 && strstr(tmp,"_ltng_objh_new(")){
                    /* evaluate simple objh-build stmt-expr to V_OBJ (schema-known arg boxing) */
                    const char *_poh = strstr(tmp, "_ltng_objh_new(");
                    if(_poh){
                        Val vobj = Vobj();
                        obj_set(&vobj, "\001objh", Vint(1));
                        const char *_sp = tmp;
                        int _ok = 1;
                        char _sync_root[256]={0};
                        while((_sp = strstr(_sp, "_ltng_objh_set(__oh,")) != NULL){
                            _sp += strlen("_ltng_objh_set(__oh,");
                            if(*_sp != '"'){ _ok=0; break; }
                            _sp++;
                            const char *_ke = strchr(_sp,'"');
                            if(!_ke){ _ok=0; break; }
                            char _key[256]={0}; size_t _kl=(size_t)(_ke-_sp); if(_kl>=sizeof(_key)) _kl=sizeof(_key)-1; memcpy(_key,_sp,_kl); _key[_kl]=0;
                            const char *_vp = _ke+1;
                            if(*_vp==',') _vp++;
                            while(*_vp==' ') _vp++;
                            Val _fv = Vnull();
                            if(*_vp=='"'){
                                _vp++; const char *_ve=_vp; while(*_ve && *_ve!='"'){ if(*_ve=='\\'&&_ve[1]) _ve++; _ve++; }
                                char _val[1024]={0}; size_t _vl=0; const char *_r=_vp; while(_r<_ve && _vl<sizeof(_val)-1){ if(*_r=='\\'&&_r[1]){ _r++; _val[_vl++]=*_r++; } else _val[_vl++]=*_r++; } _val[_vl]=0;
                                _fv = Vstr(_val);
                                _sp = _ve;
                            } else {
                                const char *_ve = _vp;
                                int _pd=0;
                                while(*_ve){ if(*_ve=='(') _pd++; else if(*_ve==')'){ if(_pd==0) break; _pd--; } else if(*_ve==',' && _pd==0) break; _ve++; }
                                char _vexpr[1024]={0}; size_t _vl=(size_t)(_ve-_vp); if(_vl>=sizeof(_vexpr)) _vl=sizeof(_vexpr)-1; memcpy(_vexpr,_vp,_vl); _vexpr[_vl]=0;
                                while(_vl>0 && (_vexpr[_vl-1]==' '||_vexpr[_vl-1]=='\t')) _vexpr[--_vl]=0;
                                char _vname[256]={0};
                                char *_qmark=strchr(_vexpr,'?');
                                if(_qmark){ size_t _nl=(size_t)(_qmark-_vexpr); if(_nl>=sizeof(_vname)) _nl=sizeof(_vname)-1; memcpy(_vname,_vexpr,_nl); _vname[_nl]=0; }
                                else { strncpy(_vname,_vexpr,sizeof(_vname)-1); }
                                char *_vn=_vname; while(*_vn==' ') _vn++;
                                char *_en=_vn+strlen(_vn); while(_en>_vn && (_en[-1]==' '||_en[-1]=='\t')) *--_en=0;
                                if(_vn[0]){
                                    /* infer root schema var from flattened field name: <root>__<field> */
                                    if(!_sync_root[0]){
                                        char *_suf = strstr(_vn, "__");
                                        if(_suf){
                                            size_t _rl=(size_t)(_suf-_vn); if(_rl<sizeof(_sync_root)){ memcpy(_sync_root,_vn,_rl); _sync_root[_rl]=0; }
                                        }
                                    }
                                    Bind *_vb = env_find(e, _vn);
                                    if(_vb) _fv = vcopy(&_vb->v);
                                    else { _ok=0; _sp=_ve; obj_set(&vobj,_key,_fv); break; }
                                }
                                _sp = _ve;
                            }
                            obj_set(&vobj, _key, _fv);
                        }
                        if(_ok){
                            if(_sync_root[0]){
                                ObjSchema *_ssc = obj_lookup(_sync_root);
                                Bind *_srb = env_find(e,_sync_root);
                                if(_ssc && _srb){ sync_name[argc]=ltng_strdup(_sync_root); sync_sc[argc]=_ssc; }
                            }
                            p2=qe; args[argc++]=vobj; continue;
                        }
                        vfree(&vobj);
                    }
                }
                if(strstr(tmp,"_ltng_")){ /* lowered runtime helper - unsafe to eval as plain expr */
                    for(int i=0;i<argc;i++) vfree(&args[i]);
                    rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered call args: %s", fname); return Vnull();
                }
                const char *ep=tmp; av=eval_expr_p(rt,e,&ep); ep=ws(ep);
                if(rt->flow==FL_NONE && (*ep==0 || ep==tmp+n)){ p2=qe; args[argc++]=av; continue; }
                vfree(&av); CLEAR_PARSE_FAIL(rt,args,argc);
            }
        }
        p2=ws(p2);
        if(*p2!=')'){
            /* unsupported arg shape */
            for(int i=0;i<argc;i++) vfree(&args[i]);
            rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered call args: %s", fname); return Vnull();
        }
    }
    if(strcmp(fname,"warn")==0){
        for(int i=0;i<argc;i++){ char *s=vtos(&args[i]); fprintf(stderr,"Warning: %s\n", s?s:""); free(s); }
        for(int i=0;i<argc;i++) vfree(&args[i]);
        return Vnull();
    }
    /* call user function */
    ASTNode *fn = find_func(rt,fname);
    if(!fn){
        for(int i=0;i<argc;i++) vfree(&args[i]);
        rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered call: %s", fname); return Vnull();
    }
    Env *local=env_new(e);
    /* bind captures for direct lowered captured-function calls */
    int cap_argc = 0;
    int cap_ids[16]; for(int _ci=0;_ci<16;_ci++) cap_ids[_ci]=-1;
    if(fn->capture_count > 0){
        /* detect leading capbox marker args */
        int ncap = fn->capture_count; if(ncap>16) ncap=16;
        int markers = 1;
        if(argc < ncap) markers = 0;
        for(int i=0;i<ncap && markers;i++){
            if(args[i].tag!=V_STR || !args[i].s || strncmp(args[i].s,"__ltng_capbox:",14)!=0) markers=0;
            else cap_ids[i] = atoi(args[i].s+14);
        }
        if(markers){
            cap_argc = ncap;
            for(int i=0;i<ncap;i++){
                const char *cn = (fn->captures && fn->captures[i]) ? fn->captures[i] : "";
                if(!cn || !cn[0]) continue;
                const char *sv = cap_box_get(cap_ids[i]); env_def(local,cn,Vstr(sv?sv:""),0,0);
                Bind *cb = env_find_local(local,cn); if(cb) cb->cap_box = cap_ids[i];
            }
        } else {
            /* AST/interp call path: bind captures from current env by name (shared mutable box) */
            cap_argc = 0;
            for(int i=0;i<ncap;i++){
                const char *cn = (fn->captures && fn->captures[i]) ? fn->captures[i] : "";
                if(!cn || !cn[0]) continue;
                Bind *vb = env_find(e,cn);
                if(vb){
                    if(vb->cap_box < 0){ char *sv=vtos(&vb->v); vb->cap_box = cap_box_new(sv); free(sv); }
                    if(vb->cap_box >= 0){
                        const char *sv = cap_box_get(vb->cap_box); env_def(local,cn,Vstr(sv?sv:""),0,0);
                        Bind *cb2 = env_find_local(local,cn); if(cb2) cb2->cap_box = vb->cap_box;
                        continue;
                    }
                }
                env_def(local,cn,Vnull(),0,0);
            }
        }
    }
    int pi2=cap_argc;
    for(ASTNode*ppar=fn->params; ppar; ppar=ppar->next){
        const char*pn=(ppar->name&&ppar->name[0])?ppar->name:((ppar->for_var&&ppar->for_var[0])?ppar->for_var:"");
        int isrest = ppar->is_variadic_rest || (fn->is_variadic && fn->variadic_name && pn && strcmp(pn, fn->variadic_name)==0);
        if(isrest){
            Val arr=Varr();
            for(int k=pi2;k<argc;k++) varr_push(&arr, vcopy(&args[k]));
            env_def(local,pn,arr,0,0);
            pi2=argc;
        } else {
            if(pi2<argc){ Val pv=vcopy(&args[pi2]); coerce_param_type(ppar,&pv); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); pi2++; }
            else if(ppar->value&&ppar->value[0]) { Val pv=eval_expr(rt,e,ppar->value); coerce_param_type(ppar,&pv); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); }
            else env_def(local,pn,Vnull(),0,0);
        }
    }
    /* if variadic_name set but not represented as param */
    if(fn->is_variadic && fn->variadic_name && fn->variadic_name[0] && !env_find_local(local, fn->variadic_name)){
        Val arr=Varr();
        /* count fixed params */
        int fixed=0; for(ASTNode*pp=fn->params; pp; pp=pp->next){ if(pp->is_variadic_rest) break; fixed++; }
        for(int k=fixed+cap_argc;k<argc;k++) varr_push(&arr, vcopy(&args[k]));
        env_def(local, fn->variadic_name, arr, 0, 0);
    }
    const char *prev_func = rt->cur_func; rt->cur_func = fname;
    /* append frame to trace stack */
    int prev_depth=rt->trace_depth; trace_push(rt,fname,(call_line>0?call_line:rt->cur_line),(call_col>0?call_col:rt->cur_col));
    exec_list(rt,local,fn->body);
    rt->trace_depth=prev_depth;
    rt->cur_func = prev_func;
    Val r = Vstr("");
    if(rt->flow==FL_RET){ vfree(&r); r=vcopy(&rt->ret); rt->flow=FL_NONE; vfree(&rt->ret); rt->ret=Vnull(); }
    else if(rt->flow==FL_NONE){ /* no explicit return */ }
    /* else leave flow (ERR/UNSUP/EXIT) */
    coerce_return_type(fn, &r);
    box_like_native(&r, fn_return_hint(fn));
    /* #3 sync back: schema-known var args passed as boxed V_OBJ (lowered call path) */
    if(rt->flow==FL_NONE || rt->flow==FL_RET){
        for(int i=0;i<argc;i++){
            if(!sync_name[i] || !sync_sc[i]) continue;
            if(args[i].tag != V_OBJ) continue;
            ObjSchema *sc = sync_sc[i];
            for(int fi=0; fi<sc->count; fi++){
                char *fvname = obj_resolve_field_alloc((char*)sync_name[i], sc->fields[fi].name);
                if(sc->fields[fi].type == TYPE_OBJECT){
                    ObjSchema *sub = obj_lookup(fvname);
                    Val *subv = obj_get_ref(&args[i], sc->fields[fi].name);
                    if(sub && subv && subv->tag==V_OBJ){
                        for(int si=0; si<sub->count; si++){
                            char *sfname = obj_resolve_field_alloc(fvname, sub->fields[si].name);
                            Val *sv = obj_get_ref(subv, sub->fields[si].name);
                            if(sv){ char *ss=vtos(sv); env_set(e, sfname, Vstr(ss?ss:"")); free(ss); }
                            free(sfname);
                        }
                    }
                } else {
                    Val *fv = obj_get_ref(&args[i], sc->fields[fi].name);
                    if(fv){ char *ss=vtos(fv); env_set(e, fvname, Vstr(ss?ss:"")); free(ss); }
                }
                free(fvname);
            }
        }
    }
    env_free(local);
    for(int i=0;i<argc;i++){ if(sync_name[i]) free((char*)sync_name[i]); vfree(&args[i]); }
    return r;
}

/* Evaluate whole-expression __ltng_call_indirect(...) call. Returns 1 if handled. */
static int try_eval_indirect_call_expr(R*rt, Env*e, const char *lowered, Val *out, ASTNode **out_fn){
    if(out_fn) *out_fn=NULL;
    if(!lowered || !strstr(lowered,"__ltng_call_indirect(")) return 0;
    const char *ci = strstr(lowered,"__ltng_call_indirect(");
    const char *pre = lowered;
    int okpre = (ci == pre);
    if(!okpre){
        if(strncmp(pre,"_ltng_v_cstr(",13)==0 && ws(pre+13)==ci) okpre=1;
        else okpre=0;
    }
    if(!okpre) return 0;
    const char *p2 = ci + strlen("__ltng_call_indirect(");
    p2 = ws(p2);
    char callee[256]={0};
    if(*p2=='"'){ p2++; size_t bi=0; while(*p2 && *p2!='"' && bi+1<sizeof(callee)){ if(*p2=='\\'&&p2[1]){p2++; callee[bi++]=*p2++; } else callee[bi++]=*p2++; } if(*p2=='"') p2++; callee[bi]=0; }
    else { size_t bi=0; while(*p2 && (isalnum((unsigned char)*p2)||*p2=='_') && bi+1<sizeof(callee)) callee[bi++]=*p2++; callee[bi]=0; }
    p2=ws(p2); if(*p2==',') p2++; p2=ws(p2);
    if(strncmp(p2,"_ltng_v_null()",14)!=0) return 0;
    p2+=14; p2=ws(p2);
    if(*p2==','){ p2++; (void)strtol(p2,(char**)&p2,10); p2=ws(p2); }
    if(*p2==','){ p2++; (void)strtol(p2,(char**)&p2,10); p2=ws(p2); }
    if(*p2==','){ p2++; (void)strtol(p2,(char**)&p2,10); p2=ws(p2); }
    Val argv2[32]; int argc2=0; int ok=1;
    while(*p2 && *p2!=')' && argc2<32){
        p2=ws(p2); if(*p2==','){ p2++; continue; } if(*p2==')') break;
        int depth=0; const char *qe=p2;
        while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ if(depth==0) break; depth--; } else if(*qe==',' && depth==0) break; qe++; }
        char tmp[2048]; size_t n=(size_t)(qe-p2); if(n==0||n>=sizeof(tmp)){ ok=0; break; }
        memcpy(tmp,p2,n); tmp[n]=0;
        Val av=Vnull(); int got=0;
        if(strstr(tmp,"_ltng_v_null()")){
            av = try_eval_lowered_call(rt,e,tmp);
            if(rt->flow==FL_UNSUP){ rt->flow=FL_NONE; rt->err[0]=0; vfree(&av); av=Vnull(); }
            else got=1;
        }
        if(!got && (strncmp(tmp,"_ltng_v_from_cstr(",18)==0 || strncmp(tmp,"_ltng_v_cstr(",13)==0 || strncmp(tmp,"_ltng_v_from_cstr_dyn(",22)==0)){
            const char *iq = tmp + (strncmp(tmp,"_ltng_v_from_cstr_dyn(",22)==0 ? 22 : (strncmp(tmp,"_ltng_v_from_cstr(",18)==0 ? 18 : 13));
            iq=ws(iq);
            if(strncmp(iq,"_ltng_ah_pack(",14)==0){
                const char *ap2=iq+14; ap2=ws(ap2);
                const char *id0=ap2; while(isalnum((unsigned char)*ap2)||*ap2=='_') ap2++;
                char aname[256]={0}; size_t an=(size_t)(ap2-id0); if(an<sizeof(aname)){ memcpy(aname,id0,an); aname[an]=0; }
                char *sfx=strstr(aname,"__ah"); if(sfx) *sfx=0;
                Bind *b=env_find(e,aname);
                if(b && (b->v.tag==V_ARR || b->v.tag==V_STR)){ av=vcopy(&b->v); got=1; }
            } else if(*iq=='"'){ char buf[1024]; size_t bi=0; iq++; while(*iq&&*iq!='"'&&bi+1<sizeof(buf)){ if(*iq=='\\'&&iq[1]){iq++; char c=*iq++; if(c=='n')buf[bi++]='\n'; else if(c=='t')buf[bi++]='\t'; else buf[bi++]=c; } else buf[bi++]=*iq++; } buf[bi]=0; if(*iq=='"') iq++; iq=ws(iq); if(*iq==')'){ av=Vstr(buf); got=1; } }
            else { const char *id0=iq; while(isalnum((unsigned char)*iq)||*iq=='_') iq++; char vn[256]={0}; size_t vl=(size_t)(iq-id0); if(vl<sizeof(vn)){ memcpy(vn,id0,vl); vn[vl]=0; } iq=ws(iq); if(*iq==')' && vn[0]){ Bind *b=env_find(e,vn); av=b?vcopy(&b->v):Vnull(); got=1; } }
        }
        if(!got && strncmp(tmp,"_ltng_v_int(",12)==0){ const char *iq=tmp+12; while(*iq=='('||*iq==' ') { if(strncmp(iq,"(long long)",11)==0) iq+=11; else iq++; } char *endp=NULL; long long vv=strtoll(iq,&endp,10); if(endp&&endp!=iq){ av=Vint(vv); got=1; } }
        if(!got && (strncmp(tmp,"_ltng_v_num(",12)==0||strncmp(tmp,"_ltng_v_float(",14)==0)){ const char *iq=(tmp[9]=='n')?tmp+12:tmp+14; while(*iq=='('||*iq==' ') { if(strncmp(iq,"(double)",8)==0) iq+=8; else iq++; } char *endp=NULL; double vv=strtod(iq,&endp); if(endp&&endp!=iq){ av=Vfloat(vv); got=1; } }
        if(!got && strncmp(tmp,"_ltng_v_string(",15)==0){ const char *iq=tmp+15; iq=ws(iq); if(*iq=='"'){ char buf[1024]; size_t bi=0; iq++; while(*iq&&*iq!='"'&&bi+1<sizeof(buf)){ if(*iq=='\\'&&iq[1]){iq++; char c=*iq++; if(c=='n')buf[bi++]='\n'; else if(c=='t')buf[bi++]='\t'; else buf[bi++]=c; } else buf[bi++]=*iq++; } buf[bi]=0; av=Vstr(buf); got=1; } else { const char *id0=iq; while(isalnum((unsigned char)*iq)||*iq=='_') iq++; char vn[256]={0}; size_t vl=(size_t)(iq-id0); if(vl<sizeof(vn)){ memcpy(vn,id0,vl); vn[vl]=0; } if(vn[0]){ Bind *b=env_find(e,vn); av=b?vcopy(&b->v):Vstr(""); got=1; } } }
        if(!got && strncmp(tmp,"_ltng_v_bool(",13)==0){ const char *iq=tmp+13; iq=ws(iq); if(*iq=='1') {av=Vbool(1); got=1;} else if(*iq=='0'){av=Vbool(0); got=1;} }
        if(!got && strcmp(tmp,"_ltng_v_null()")==0){ av=Vnull(); got=1; }
        if(!got){ const char *ep=tmp; av=eval_expr_p(rt,e,&ep); ep=ws(ep); if(!(rt->flow==FL_NONE && (*ep==0||ep==tmp+n))){ vfree(&av); rt->flow=FL_NONE; rt->err[0]=0; ok=0; break; } got=1; }
        argv2[argc2++]=av; p2=qe;
    }
    if(ok){
        const char *fname2 = callee;
        Bind *cb = env_find(e, callee);
        if(cb && cb->v.tag==V_STR && cb->v.s) fname2 = cb->v.s;
        /* closure string: fnname\001name\002value... */
        char fnbase[256]; memset(fnbase,0,sizeof(fnbase));
        const char *capseg = NULL;
        {
            const char *sep = fname2 ? strchr(fname2,'\001') : NULL;
            if(sep){ size_t bl=(size_t)(sep-fname2); if(bl>=sizeof(fnbase)) bl=sizeof(fnbase)-1; memcpy(fnbase,fname2,bl); fnbase[bl]=0; capseg=sep+1; fname2=fnbase; }
        }
        ASTNode *fn = find_func(rt,fname2);
        if(fn){
            Env *local=env_new(e);
            /* bind captured vars (shared box or read-only snapshot) */
            if(capseg) bind_captures(local, capseg);
            int pi=0;
            for(ASTNode*ppar=fn->params; ppar; ppar=ppar->next){
                const char*pn=(ppar->name&&ppar->name[0])?ppar->name:((ppar->for_var&&ppar->for_var[0])?ppar->for_var:"");
                int isrest = ppar->is_variadic_rest || (fn->is_variadic && fn->variadic_name && pn && strcmp(pn, fn->variadic_name)==0);
                if(isrest){ Val arr=Varr(); for(int k=pi;k<argc2;k++) varr_push(&arr, vcopy(&argv2[k])); env_def(local,pn,arr,0,0); pi=argc2; }
                else if(pi<argc2){ Val pv=vcopy(&argv2[pi]); coerce_param_type(ppar,&pv); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); pi++; }
                else if(ppar->value&&ppar->value[0]) { Val pv=eval_expr(rt,e,ppar->value); coerce_param_type(ppar,&pv); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); }
                else env_def(local,pn,Vnull(),0,0);
            }
            if(fn->is_variadic && fn->variadic_name && fn->variadic_name[0] && !env_find_local(local, fn->variadic_name)){
                Val arr=Varr(); int fixed=0; for(ASTNode*pp=fn->params; pp; pp=pp->next){ if(pp->is_variadic_rest) break; fixed++; }
                for(int k=fixed;k<argc2;k++) varr_push(&arr, vcopy(&argv2[k]));
                env_def(local, fn->variadic_name, arr, 0, 0);
            }
            const char *prev_func = rt->cur_func; rt->cur_func = fname2;
            int cl=0,cc=0; lowered_line_col(lowered,&cl,&cc); int prev_depth=rt->trace_depth; trace_push(rt,fname2,(cl>0?cl:rt->cur_line),(cc>0?cc:rt->cur_col));
            exec_list(rt,local,fn->body);
            rt->trace_depth=prev_depth;
            rt->cur_func = prev_func;
            Val rv = Vstr("");
            if(rt->flow==FL_RET){ vfree(&rv); rv=vcopy(&rt->ret); rt->flow=FL_NONE; vfree(&rt->ret); rt->ret=Vnull(); }
            else if(rt->flow==FL_NONE){ /* no explicit return */ }
            else { vfree(&rv); rv=Vnull(); env_free(local); for(int i=0;i<argc2;i++) vfree(&argv2[i]); if(out) *out=rv; return -1; }
            env_free(local);
            for(int i=0;i<argc2;i++) vfree(&argv2[i]);
            if(out_fn) *out_fn=fn;
            if(out) *out=rv;
            return 1;
        }
    }
    for(int i=0;i<argc2;i++) vfree(&argv2[i]);
    return 0;
}

static Val eval_node(R*rt, Env*e, ASTNode*n){
    if(!n) return Vnull();
    if(n->type == NODE_ARRAY_PUSH || n->type == NODE_ARRAY_SET || n->type == NODE_ARRAY_INSERT){
        return eval_expr(rt,e, n->value ? n->value : "0");
    }
    if(getenv("LTNG_INTERP_DEBUG")) fprintf(stderr,"[interp] node type=%d name=%s value=%s src=%s is_expr=%d is_var=%d vt=%d vspan=%d:%d-%d:%d\n", (int)n->type, n->name?n->name:"", n->value?n->value:"", n->src_expr?n->src_expr:"(null)", n->is_expr, n->is_variable, (int)n->var_type, n->v_sl,n->v_sc,n->v_el,n->v_ec);
    if(n->type == NODE_CALL){
        return call_func_node(rt,e,n);
    }
    if(n->type == NODE_ARRAY_ACCESS){
        Bind *b=env_find(e,n->name);
        if(b && b->v.tag==V_STR) varr_ensure_pipe(&b->v);
        if(b && b->v.tag==V_ARR && b->v.a){
            long long idx=0;
            if(n->array_index && n->array_index[0]){ const char *p=n->array_index; Val iv=eval_expr_p(rt,e,&p); idx=vtoi(&iv); vfree(&iv); }
            long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
            if(idx!=0 && i0>=0 && i0<b->v.a->n) return vcopy(&b->v.a->v[i0]);
        }
        return Vnull();
    }
    if(n->value && strstr(n->value, "/*ltngobj:")){
        const char *lp=n->value;
        Val r=eval_expr_p(rt,e,&lp);
        lp=ws(lp);
        if(rt->flow==FL_NONE && *lp==0){
            if(n->var_type==TYPE_BOOL && (r.tag==V_INT||r.tag==V_FLOAT||r.tag==V_NULL)){ int bv=vtruth(&r); vfree(&r); r=Vbool(bv); }
            return r;
        }
        vfree(&r);
        if(rt->flow!=FL_ERR){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported computed obj field expression"); }
        return Vnull();
    }
    if(n->value && strncmp(ws(n->value), "({", 2) == 0 && strstr(n->value, "LtngValue __cr=") && strstr(n->value, "/*ltngsync:")){
        Val r = try_eval_synced_cexpr(rt, e, n->value);
        if(rt->flow==FL_NONE && n->var_type==TYPE_BOOL && (r.tag==V_INT||r.tag==V_FLOAT||r.tag==V_NULL)){ int bv=vtruth(&r); vfree(&r); r=Vbool(bv); }
        return r;
    }
    if(n->is_variable){
        const char *vn = (n->name && n->name[0]) ? n->name : ((n->value && n->value[0]) ? n->value : NULL);
        if(vn){
            Bind*b=env_find(e,vn);
            if(b) return vcopy(&b->v);
            /* flattened object field fallback: obj__field */
            const char *sep = strstr(vn, "__");
            if(sep){
                char root[256]; size_t rl=(size_t)(sep-vn); if(rl>=sizeof(root)) rl=sizeof(root)-1;
                memcpy(root,vn,rl); root[rl]=0;
                Bind *rb = env_find(e, root);
                if(rb && rb->v.tag==V_OBJ){
                    const char *rest = sep+2;
                    const char *sep2 = strstr(rest,"__");
                    if(!sep2){
                        Val *fv = obj_get_ref(&rb->v, rest);
                        if(fv) return vcopy(fv);
                    } else {
                        char k1[256]; size_t k1l=(size_t)(sep2-rest); if(k1l>=sizeof(k1)) k1l=sizeof(k1)-1; memcpy(k1,rest,k1l); k1[k1l]=0;
                        Val *sub = obj_get_ref(&rb->v, k1);
                        if(sub && sub->tag==V_OBJ){
                            Val *fv = obj_get_ref(sub, sep2+2);
                            if(fv) return vcopy(fv);
                        }
                    }
                }
            }
        }
        return Vnull();
    }
    /* prefer src_expr (original source) / source span */
    char *src = node_src_expr(rt,n);
    const char *expr = src ? src : n->value;
    const char *lowered = n->value; /* always keep lowered for pattern matching */
    if(!expr) { free(src); return Vnull(); }
    /* Lowered float inc/dec stmt-exprs carry the mutation; source ++x / x++ does not.
     * Direct lowered _ltng_objh_field reads must also follow native handle semantics. */
    if(lowered && is_special_lowered_expr(lowered)){
        free(src); src=NULL; expr=lowered;
    }
    /* avoid bad narrow spans: if span slice is a simple ident but lowered is a different ident/expr, prefer lowered */
    if(src && lowered && lowered[0]){
        int src_simple=1;
        for(const char*p=src;*p;p++){ if(!(isalnum((unsigned char)*p)||*p=='_')){ src_simple=0; break; } }
        if(src_simple && strcmp(src, lowered)!=0){ free(src); src=NULL; expr=lowered; }
        else if(strstr(lowered,"_ltng_strict_") || strstr(lowered,"_ltng_str_truthy") || strstr(lowered,"_ltng_to_")){
            free(src); src=NULL; expr=lowered;
        } else {
            /* Mismatched span can point at a different expression (e.g. "a / b"
             * when lowered is a comparison). Prefer lowered when comparison shape disagrees. */
            int lcmp = (strstr(lowered,"==")||strstr(lowered,"!=")||strstr(lowered,"<=")||strstr(lowered,">=")||
                        (strchr(lowered,'<')!=NULL) || (strchr(lowered,'>')!=NULL));
            int scmp = (strstr(src,"==")||strstr(src,"!=")||strstr(src,"<=")||strstr(src,">=")||
                        (strchr(src,'<')!=NULL) || (strchr(src,'>')!=NULL));
            if(lcmp != scmp){ free(src); src=NULL; expr=lowered; }
        }
    }
    if(expr!=lowered && lowered && lowered[0] &&
       (strstr(lowered,"_LTNG_NZDIV_") || strstr(lowered,"_LTNG_DIV_D(") || strstr(lowered,"_LTNG_FMOD_D(") || strstr(lowered,"_LTNG_MOD_LL(") || strstr(lowered,"_LTNG_NZMOD_")) &&
       !strstr(lowered,"({") && !strstr(lowered,"_ltng_arr_") && !strstr(lowered,"_ltng_ah_") && !strstr(lowered,"_ltng_obj_") && !strstr(lowered,"_ltng_ds_")){
        if(src) free(src);
        src=NULL; expr=lowered;
    }
    if(expr!=lowered && lowered && lowered[0]){
        int num_only=1; const char *q=lowered;
        while(*q){ char c=*q; if(!(isdigit((unsigned char)c)||c==' '||c=='+'||c=='-'||c=='*'||c=='/'||c=='%'||c=='('||c==')'||c=='.'||c=='\t')){ num_only=0; break; } q++; }
        if(num_only && q!=lowered){ if(src) free(src); src=NULL; expr=lowered; }
    }
    /* Direct lowered _ltng_objh_field(IDENT, "FIELD") */
    {
        char ov[256], of[256];
        if(is_direct_objh_field_call(lowered,ov,sizeof(ov),of,sizeof(of))){
            Bind *b=env_find(e,ov);
            if(!b){
                free(src); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported objh field variable"); return Vnull();
            }
            Val out=Vstr("");
            if(b->v.tag==V_OBJ){
                Val *fv=obj_get_ref(&b->v,of);
                if(fv) out=vcopy(fv);
            } else if(b->v.tag==V_STR && b->v.s && is_objh_handle(&b->v)){
                /* opaque handle string in interp - no runtime table */
                free(src); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported opaque objh field"); return Vnull();
            } else {
                /* flattened/plain object param: try flattened field var <obj>__<field> */
                char fvn[600]; snprintf(fvn,sizeof(fvn),"%s__%s", ov, of);
                Bind *fb=env_find(e,fvn);
                if(fb) out=vcopy(&fb->v);
            }
            free(src); return out;
        }
    }

    /* flat multidim array read (lowered stmt-expr, 4D+) */
    if(expr && strstr(expr,"__i3") && strstr(expr,"_ltng_arr_get(") && (strstr(expr,"__idx = __i0 *") || strstr(expr,"__idx = __idx *"))){
        Val mv=Vnull(); int mr=eval_multidim_arr_get(rt,e,expr,&mv);
        if(mr==1 && !(mv.tag==V_STR && mv.s && mv.s[0]==0)){
            if(src) free(src);
            return mv;
        }
        if(mr==-1){ if(src) free(src); return Vnull(); }
        vfree(&mv);
    }
    /* unsupported error stack/trace fields (format must match runtime) */
    if(lowered && (strstr(lowered,"__stack") || strstr(lowered,"__trace") || strstr(lowered,"__function"))) {
        /* narrow: strcmp(a__stack/b__trace/etc, b__trace/...) == 0/!=0 */
        const char *sc = strstr(lowered, "strcmp(");
        if(sc){
            const char *p1=sc+7; p1=ws(p1);
            const char *id1s=p1; while(isalnum((unsigned char)*p1)||*p1=='_') p1++; size_t id1n=(size_t)(p1-id1s);
            p1=ws(p1);
            if(*p1==',' && id1n>0){
                p1++; p1=ws(p1);
                const char *id2s=p1; while(isalnum((unsigned char)*p1)||*p1=='_') p1++; size_t id2n=(size_t)(p1-id2s);
                p1=ws(p1);
                if(*p1==')' && id2n>0){
                    p1++; p1=ws(p1);
                    int want_eq = -1;
                    if(p1[0]=='='&&p1[1]=='='){ want_eq=1; p1+=2; }
                    else if(p1[0]=='!'&&p1[1]=='='){ want_eq=0; p1+=2; }
                    if(want_eq>=0){
                        p1=ws(p1);
                        long eqv = strtol(p1,(char**)&p1,10);
                        char n1[256]={0}, n2[256]={0};
                        if(id1n<sizeof(n1) && id2n<sizeof(n2)){
                            memcpy(n1,id1s,id1n); n1[id1n]=0; memcpy(n2,id2s,id2n); n2[id2n]=0;
                            Bind *b1=env_find(e,n1); Bind *b2=env_find(e,n2);
                            if(b1 && b2){
                                char *s1=vtos(&b1->v); char *s2=vtos(&b2->v);
                                int eq = (strcmp(s1?s1:"", s2?s2:"")==0);
                                free(s1); free(s2);
                                int result = (want_eq==1) ? (eq == (eqv==0)) : (eq != (eqv==0));
                                free(src); return Vbool_cmp(result?1:0);
                            }
                        }
                    }
                }
            }
        }
        /* allow simple reads of bound __function/__trace/__stack vars */
        {
            const char *pp=ws(lowered);
            const char *id0=pp; while(isalnum((unsigned char)*pp)||*pp=='_') pp++;
            size_t idn=(size_t)(pp-id0); pp=ws(pp);
            if(idn>0 && *pp==0){
                char nm[256]={0}; if(idn<sizeof(nm)){
                    memcpy(nm,id0,idn); nm[idn]=0;
                    if(strstr(nm,"__function") || strstr(nm,"__trace") || strstr(nm,"__stack")){
                        Bind *b=env_find(e,nm);
                        if(b){ free(src); return vcopy(&b->v); }
                    }
                }
            }
        }
        rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported error stack/trace field"); free(src); return Vnull();
    }
    /* narrow typeof_s lowering: evaluate only a whole-expression
     * _ltng_v_typeof_s(<direct/indirect lowered call>) and map using native
     * box-ret tag semantics for that call's return hint. */
    if(lowered && strstr(lowered,"_ltng_v_typeof_s(")){
        const char *ts = strstr(lowered,"_ltng_v_typeof_s(");
        const char *pre = ws(lowered);
        int wrapped = (strncmp(pre,"_ltng_v_cstr(",13)==0 && ws(pre+13)==ts);
        if(pre==ts || wrapped){
            const char *inner = ts + strlen("_ltng_v_typeof_s(");
            int depth=1; const char *qe=inner;
            while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
            if(*qe==')'){
                const char *after = ws(qe+1);
                if(wrapped){ if(*after==')') after=ws(after+1); }
                if(*after==0){
                    size_t ilen=(size_t)(qe-inner);
                    if(ilen>0 && ilen<8192){
                        char *arg=(char*)malloc(ilen+1);
                        if(arg){
                            memcpy(arg,inner,ilen); arg[ilen]=0;
                            if(is_direct_lowered_call(arg) && !strstr(arg,"({")){
                                const char *fnstart=ws(arg);
                                const char *fnend=fnstart; while(isalnum((unsigned char)*fnend)||*fnend=='_') fnend++;
                                char fname[128]={0}; size_t fnl=(size_t)(fnend-fnstart); if(fnl>=sizeof(fname)) fnl=0; if(fnl){ memcpy(fname,fnstart,fnl); fname[fnl]=0; }
                                ASTNode *fn=find_func(rt,fname);
                                if(fn){
                                    Val rv = try_eval_lowered_call(rt,e,arg);
                                    if(rt->flow==FL_NONE){
                                        box_like_native(&rv, fn_return_hint(fn));
                                        const char *t="null";
                                        switch(rv.tag){ case V_INT: t="int"; break; case V_FLOAT: t="float"; break; case V_NUM: t="num"; break; case V_BOOL: t="bool"; break; case V_STR: t="string"; break; case V_ARR: t="array"; break; case V_OBJ: t="object"; break; default: t="null"; break; }
                                        vfree(&rv); free(arg); free(src); return Vstr(t);
                                    }
                                    vfree(&rv); free(arg); free(src); return Vnull();
                                }
                            }
                            if(strncmp(ws(arg),"__ltng_call_indirect(",21)==0){
                                Val rv=Vnull(); ASTNode *cfn=NULL;
                                int irc = try_eval_indirect_call_expr(rt,e,arg,&rv,&cfn);
                                if(irc==1){
                                    box_like_native(&rv, fn_return_hint(cfn));
                                    const char *t="null";
                                    switch(rv.tag){ case V_INT: t="int"; break; case V_FLOAT: t="float"; break; case V_NUM: t="num"; break; case V_BOOL: t="bool"; break; case V_STR: t="string"; break; case V_ARR: t="array"; break; case V_OBJ: t="object"; break; default: t="null"; break; }
                                    vfree(&rv); free(arg); free(src); return Vstr(t);
                                }
                                vfree(&rv); free(arg); free(src);
                                if(irc<0) return Vnull();
                                rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported typeof_s lowering"); return Vnull();
                            }
                            free(arg);
                        }
                    }
                }
            }
        }
        rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported typeof_s lowering"); free(src); return Vnull();
    }
    /* Narrow: bool-from-string C pattern: (name[0]=='t'?1:0) */
    if(lowered && lowered[0]=='(' && strstr(lowered,"[0]=='t'") && strstr(lowered,"?1:0") && !strstr(lowered,"_ltng_")){
        const char *pp = lowered+1; while(*pp=='(' || *pp==' ') pp++;
        char vname[256]={0}; size_t vi=0; while(pp[vi] && (isalnum((unsigned char)pp[vi])||pp[vi]=='_') && vi+1<sizeof(vname)){ vname[vi]=pp[vi]; vi++; } vname[vi]=0;
        if(vname[0] && strncmp(pp+vi,"[0]=='t'?1:0)",12)==0){
            /* ensure whole expression is only this pattern (possibly wrapped in parens) */
            const char *aft = pp+vi+12;
            int only=1;
            for(const char *q=aft; *q; q++){ if(*q==')' || *q==' ' || *q=='\t') continue; only=0; break; }
            if(only){
                Bind *b = env_find(e,vname);
                if(b){ int istrue = vtruth(&b->v); free(src); return Vbool(istrue); }
            }
        }
    }
    /* lowered tochar pattern: (_ltng_is_num_str(X)?((char[]){(char)atoll(X),0}):((char[]){(X)[0]? (X)[0]:0,0})) */
    if(lowered && strstr(lowered,"_ltng_is_num_str(") && strstr(lowered,"((char[])")){
        const char *pnum = strstr(lowered, "_ltng_is_num_str(");
        if(pnum){
            pnum += strlen("_ltng_is_num_str(");
            pnum = ws(pnum);
            const char *id0=pnum; while(isalnum((unsigned char)*pnum)||*pnum=='_') pnum++;
            size_t il=(size_t)(pnum-id0);
            if(il>0 && il<256){
                char nm[256]; memcpy(nm,id0,il); nm[il]=0;
                const char *after = ws(pnum);
                if(*after==')'){
                    Bind *b=env_find(e,nm);
                    if(b){
                        char *sv=vtos(&b->v);
                        char outc[2]={0,0};
                        if(interp_is_num_str(sv)) outc[0]=(char)atoll(sv?sv:"0");
                        else outc[0]=(sv&&sv[0])?sv[0]:0;
                        free(sv);
                        free(src);
                        return Vstr(outc);
                    }
                }
            }
        }
    }
    if(!n->is_expr){
        /* literal */
        if(n->var_type==TYPE_STRING) { char *iv = interp_string(rt,e,n->value?n->value:""); Val rv=Vstr(iv); free(iv); free(src); return rv; }
        if(n->var_type==TYPE_BOOL) { int bv=(n->value && (strcmp(n->value,"true")==0||strcmp(n->value,"1")==0)); free(src); return Vbool(bv); }
        if(n->var_type==TYPE_INT) { long long iv=atoll(n->value?n->value:"0"); free(src); return Vint(iv); }
        if(n->var_type==TYPE_FLOAT) { double fv=atof(n->value?n->value:"0"); free(src); return Vfloat(fv); }
        if(n->var_type==TYPE_NUM) { const char *vv=n->value?n->value:"0"; Val rv=strchr(vv,'.')?Vfloat(atof(vv)):Vint(atoll(vv)); free(src); return rv; }
        if(n->var_type==TYPE_NULL) { free(src); return Vnull(); }
        { Val rv=Vstr(n->value?n->value:""); free(src); return rv; }
    }
    /* lowered length pattern: (int)(a__ah->len) */
    if(lowered && strstr(lowered, "__ah->len") && !strstr(lowered, "_ltng_arr_get(") && !strstr(lowered,"({") && !strstr(lowered,"_ltng_arr_") && !strstr(lowered,"_ltng_ds_") && !strstr(lowered,"_ltng_ah_pack")){
        const char *lnp=strstr(lowered,"__ah->len");
        const char *p0=lnp; while(p0>lowered && (isalnum((unsigned char)p0[-1])||p0[-1]=='_')) p0--;
        size_t nlen=(size_t)(lnp-p0); char aname[256];
        if(nlen<sizeof(aname)){
            memcpy(aname,p0,nlen); aname[nlen]=0;
            /* only handle when the whole expression is just this length read (optionally cast/parens) */
            const char *aft = lnp + strlen("__ah->len");
            int only_len = 1;
            /* prefix must be only casts/parens/spaces */
            for(const char *pp=lowered; pp<p0; pp++){ char c=*pp; if(c=='('||c==')'||c==' '||c=='\t') continue; if(strncmp(pp,"int",3)==0){ pp+=2; continue; } if(strncmp(pp,"long",4)==0){ pp+=3; continue; } only_len=0; break; }
            /* suffix must be only parens/spaces */
            for(const char *pp=aft; only_len && *pp; pp++){ char c=*pp; if(c=='('||c==')'||c==' '||c=='\t') continue; only_len=0; break; }
            if(only_len){
                Bind*b=env_find(e,aname);
                if(b && b->v.tag==V_ARR && b->v.a){ free(src); return Vint(b->v.a->n); }
                if(b && b->v.tag==V_STR){ free(src); return Vint((long long)strlen(b->v.s?b->v.s:"")); }
            }
        }
    }
    if (lowered && strstr(lowered, "_ltng_")) {
        if(strstr(lowered,"__ltng_call_indirect(")){
            Val rv=Vnull(); ASTNode *cfn=NULL;
            int irc=try_eval_indirect_call_expr(rt,e,lowered,&rv,&cfn);
            if(irc==1){ box_like_native(&rv, fn_return_hint(cfn)); free(src); return rv; }
            if(irc<0){ free(src); return Vnull(); }
            vfree(&rv);
        }
        /* Closure construction: build closure string "fn\001name\003boxid..." with
         * shared mutable capture boxes, matching _ltng_cap_mkbox in emitted C.
         * Skip when embedded inside a real lowered call (which also contains _ltng_v_null()). */
        if(strstr(lowered, "_ltng_cap_mkbox(&") && !strstr(lowered, "_ltng_v_null()")){
            const char *q = strchr(lowered,'"');
            if(q){
                q++; const char *qe=q; while(*qe && *qe!='"') qe++;
                char fnname[256]={0}; size_t fnl=(size_t)(qe-q); if(fnl<sizeof(fnname)){ memcpy(fnname,q,fnl); fnname[fnl]=0; }
                /* collect capture names */
                char capnames[16][256]; int capcount=0;
                const char *p2=lowered;
                while((p2=strstr(p2,"_ltng_cap_mkbox(&"))!=NULL){
                    p2 += strlen("_ltng_cap_mkbox(&");
                    const char *id0=p2; while(isalnum((unsigned char)*p2)||*p2=='_') p2++;
                    size_t vl=(size_t)(p2-id0);
                    if(capcount<16 && vl<256){ memcpy(capnames[capcount],id0,vl); capnames[capcount][vl]=0; capcount++; }
                }
                /* C runtime boxes every captured local via _ltng_cap_mkbox(&local),
                 * so all closures sharing a local share one box even if one only reads. */
                if(fnname[0] && capcount>0){
                    char capbuf[1024]; size_t capn=0; capbuf[0]=0; int okcap=1;
                    for(int ci=0; ci<capcount; ci++){
                        Bind *bb=env_find(e,capnames[ci]);
                        char *vs = bb?vtos(&bb->v):Sdup("");
                        int box = bb ? bb->cap_box : -1;
                        if(box<0){ box=cap_box_new(vs); if(bb && box>=0) bb->cap_box=box; }
                        if(box<0){ okcap=0; free(vs); break; }
                        char segbuf[64]; snprintf(segbuf,sizeof(segbuf),"\003%d",box);
                        size_t sl=strlen(segbuf); size_t vl=strlen(capnames[ci]);
                        if(capn+1+vl+sl+1 < sizeof(capbuf)){
                            capbuf[capn++]='\001';
                            memcpy(capbuf+capn,capnames[ci],vl); capn+=vl;
                            memcpy(capbuf+capn,segbuf,sl); capn+=sl;
                            capbuf[capn]=0;
                        } else { okcap=0; free(vs); break; }
                        free(vs);
                    }
                    if(okcap){
                        char out[1536]; snprintf(out,sizeof(out),"%s%s", fnname, capbuf); free(src); return Vstr(out);
                    }
                }
                /* unrepresentable capture: fall through to lowered-expr unsup */
            }
        }
        /* recognize only a single, pure array-get stmt-expr that is the whole
         * lowered expression. Embedded/larger expressions must not be reduced
         * to just the array element here. */
        const char *ag = strstr(lowered, "_ltng_arr_get(");
        if(ag && count_substr(lowered,"_ltng_arr_get(")==1 && stmt_expr_span(lowered,NULL) && arr_get_bodies_pure(lowered)){
            /* try to extract array name: look for <name>__ah->d */
            const char *ah = strstr(lowered, "__ah->d");
            if(ah){
                /* walk back to identifier start */
                const char *p0=ah; while(p0>lowered && (isalnum((unsigned char)p0[-1])||p0[-1]=='_')) p0--;
                size_t nlen=(size_t)(ah-p0);
                char aname[256]; if(nlen<sizeof(aname)){ memcpy(aname,p0,nlen); aname[nlen]=0;
                    Bind *b=env_find(e,aname);
                    if(b && b->v.tag==V_ARR && b->v.a){
                        long long idx=0;
                        int ir=eval_i0_from_body(rt,e,lowered,&idx);
                        if(ir<0){ free(src); return Vnull(); } /* preserve catchable error */
                        if(ir>0){
                            long long n=b->v.a->n;
                            if(idx==0){ free(src); rt_throw(rt,"Error","Array index 0 is invalid (1-based indexing)",0,0); return Vnull(); }
                            long long i0 = idx>0 ? idx-1 : n+idx;
                            if(i0>=0 && i0<n){
                                Val rv=vcopy(&b->v.a->v[i0]);
                                Val out=Vnull(); int ar=apply_arr_get_objfield_suffix(rt, lowered, &rv, &out);
                                if(ar!=0){ vfree(&rv); free(src); return out; }
                                free(src); return rv;
                            }
                            /* out of bounds: native arr_get returns ""/0 depending on context */
                            if(lowered && (strstr(lowered,"atoll(") || strstr(lowered,"atof("))){
                                int isf = (strstr(lowered,"atof(")!=NULL);
                                free(src); return isf?Vfloat(0.0):Vint(0);
                            }
                            free(src); return Vstr("");
                        }
                        { Val mv=Vnull(); int mr=eval_multidim_arr_get(rt,e,lowered,&mv); if(mr==-1){ free(src); return Vnull(); } if(mr==1){ free(src); return mv; } }
                    }
                }
            }
        }
        /* simple strlen: _ltng_strlen_unicode(<expr>) */
        {
            const char *slp = strstr(lowered, "_ltng_strlen_unicode(");
            if(slp){
                const char *p2 = slp + strlen("_ltng_strlen_unicode(");
                Val sv = eval_expr_p(rt,e,&p2);
                char *ss = vtos(&sv); long long n=(long long)strlen(ss?ss:"");
                free(ss); vfree(&sv); free(src); return Vint(n);
            }
        }
        /* simple length: (int)(a__ah->len) */
        const char *lnp = strstr(expr, "__ah->len");
        if(lnp && !strstr(expr, "_ltng_arr_get(") && !strstr(expr,"({") && !strstr(lowered,"_ltng_arr_") && !strstr(lowered,"_ltng_ds_") && !strstr(lowered,"_ltng_ah_pack")){
            const char *p0=lnp; while(p0>expr && (isalnum((unsigned char)p0[-1])||p0[-1]=='_')) p0--;
            /* Only a whole-expression (optionally cast) __ah->len read; do not
             * hijack larger expressions that merely contain __ah->len in an arg. */
            int whole=1;
            static const char *casts[]={"long long)","double)","float)","long)","int)"};
            for(const char *q=expr; q<p0; q++){
                char c=*q;
                if(c=='(' || c==')' || c==' ' || c=='\t') continue;
                int matched=0;
                for(size_t k=0;k<sizeof(casts)/sizeof(casts[0]);k++){
                    size_t cl=strlen(casts[k]);
                    if(q+cl<=p0 && strncmp(q,casts[k],cl)==0){ q+=cl-1; matched=1; break; }
                }
                if(!matched){ whole=0; break; }
            }
            for(const char *q=lnp+7; *q; q++){ if(*q!=')' && *q!=' ' && *q!='\t' && *q!=';'){ whole=0; break; } }
            size_t nlen=(size_t)(lnp-p0);
            char aname[256]; if(whole && nlen<sizeof(aname)){ memcpy(aname,p0,nlen); aname[nlen]=0;
                Bind *b=env_find(e,aname);
                if(b && b->v.tag==V_ARR && b->v.a){ free(src); return Vint(b->v.a->n); }
                if(b && b->v.tag==V_STR){ free(src); return Vint((long long)strlen(b->v.s?b->v.s:"")); }
            }
        }
        /* _ltng_ah_pack(name__ah->d, name__ah->len, name__ah->cap) -- only when
         * the whole lowered expression is a pack/unbox wrapper, not an argument
         * inside a larger function call. */
        if(lowered && strstr(lowered, "_ltng_ah_pack(") && !strstr(lowered,"({") && !strstr(lowered,"_ltng_arr_") && !strstr(lowered,"_ltng_v_null()")){
            const char *ap = strstr(lowered, "_ltng_ah_pack(") + strlen("_ltng_ah_pack(");
            ap=ws(ap);
            const char *id0=ap; while(isalnum((unsigned char)*ap)||*ap=='_') ap++;
            char aname[256]={0}; size_t an=(size_t)(ap-id0); if(an<sizeof(aname)){ memcpy(aname,id0,an); aname[an]=0; }
            char *sfx=strstr(aname,"__ah"); if(sfx) *sfx=0;
            /* for-in temp arrays may depend on copy/slice mutations not executed by interpreter */
            /* for-in temp arrays may depend on copy/slice mutations not executed by interpreter */
            if(strncmp(aname,"__fi_",5)==0){ free(src); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"for-in temp array pack"); return Vnull(); }
            Bind *b=env_find(e,aname);
            if(b && b->v.tag==V_ARR){ free(src); return vcopy(&b->v); }
        }
            /* Narrow: sum of int element-read stmt-exprs (atoll(v_cstr(ah->d[i])) + ...). */
            if(lowered && strstr(lowered,"atoll(_ltng_v_cstr(__ah->d[__i]))") && strstr(lowered,"_ltng_ah_unbox(") &&
               strstr(lowered,"int __i=(int)(") && strstr(lowered,"}) + ({")){
                /* find each stmt-expr segment */
                long long total=0; int ok=1; int cnt=0;
                const char *pp2 = lowered;
                while(*pp2){
                    const char *sx = strstr(pp2,"({");
                    if(!sx) break;
                    /* extract this stmt-expr body */
                    const char *q=sx+2; int depth=1;
                    while(*q && depth>0){ if(*q=='"'){ q++; while(*q&&*q!='"'){ if(*q=='\\'&&q[1]) q+=2; else q++; } if(*q=='"') q++; continue; } if(*q=='{'){ depth++; q++; continue; } if(*q=='}'){ depth--; if(depth==0){ q++; break; } q++; continue; } q++; }
                    if(depth!=0) { ok=0; break; }
                    /* q now points to ')' closing the stmt-expr ({ ... }) */
                    const char *after_stmt = q;
                    if(*after_stmt==')') after_stmt++;
                    size_t bl=(size_t)(q-(sx+2)); char body2[4096]; if(bl>=sizeof(body2)){ ok=0; break; } memcpy(body2,sx+2,bl); body2[bl]=0;
                    /* must be the int element read pattern */
                    const char *unb = strstr(body2,"_ltng_ah_unbox(");
                    const char *idxp = strstr(body2,"int __i=(int)(");
                    if(!unb || !idxp || !strstr(body2,"atoll(_ltng_v_cstr(__ah->d[__i]))")){ ok=0; break; }
                    unb += strlen("_ltng_ah_unbox(");
                    const char *pname = unb;
                    if(strncmp(pname,"_ltng_ah_pack(",14)==0) pname += 14;
                    pname = ws(pname);
                    char aname[256]={0}; size_t ai=0; while(pname[ai] && (isalnum((unsigned char)pname[ai])||pname[ai]=='_') && ai+1<sizeof(aname)){ aname[ai]=pname[ai]; ai++; } aname[ai]=0;
                    char rawname2[256]; snprintf(rawname2,sizeof(rawname2),"%s",aname);
                    char *sfx2=strstr(aname,"__ah"); if(sfx2) *sfx2=0;
                    Bind *b = aname[0]?env_find(e,aname):NULL;
                    if(!b && rawname2[0]) b=env_find(e,rawname2);
                    idxp += strlen("int __i=(int)(");
                    const char *ep2=idxp; Val iv=eval_expr_p(rt,e,&ep2);
                    if(rt->flow!=FL_NONE || !b || b->v.tag!=V_ARR || !b->v.a){ vfree(&iv); ok=0; rt->flow=FL_NONE; rt->err[0]=0; break; }
                    long long idx=vtoi(&iv); vfree(&iv);
                    long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
                    long long n=0; if(i0>=0 && i0<b->v.a->n){ Val el=vcopy(&b->v.a->v[i0]); n=vtoi(&el); vfree(&el); }
                    total += n; cnt++;
                    pp2=after_stmt;
                    while(*pp2==' '||*pp2=='\t'||*pp2=='\n'||*pp2=='\r') pp2++;
                    if(*pp2=='+'){ pp2++; continue; }
                    if(*pp2==0) break;
                    /* only + is supported here */
                    ok=0; break;
                }
                if(ok && cnt>=2){ free(src); return Vint(total); }
                rt->flow=FL_NONE; rt->err[0]=0;
            }
            /* Narrow: concat_dyn("arr=", <array-join stmt-expr>) for array stringification. */
            if(lowered && strncmp(ws(lowered),"_ltng_concat_dyn(2, \"arr=\",",27)==0 &&
               strstr(lowered,"_ltng_ds_append(&__r,\", \")") &&
               strstr(lowered,"_ltng_ds_append(&__r,_ltng_v_cstr(__ah->d[_i]))") &&
               strstr(lowered,"_ltng_arena_push(__r)")){
                Val srcarr = Vnull(); int src_owned=0; int got=0;
                const char *pk = strstr(lowered,"_ltng_ah_unbox(_ltng_ah_pack(");
                if(pk){
                    pk += strlen("_ltng_ah_unbox(_ltng_ah_pack(");
                    pk=ws(pk);
                    const char *id0=pk; while(isalnum((unsigned char)*pk)||*pk=='_') pk++;
                    char aname[256]={0}; size_t an=(size_t)(pk-id0); if(an>=sizeof(aname)) an=sizeof(aname)-1; memcpy(aname,id0,an); aname[an]=0;
                    char rawname[256]; snprintf(rawname,sizeof(rawname),"%s", aname);
                    char *sfx2=strstr(aname,"__ah"); if(sfx2) *sfx2=0;
                    Bind *b = aname[0]?env_find(e,aname):NULL;
                    if(!b && rawname[0]) b=env_find(e,rawname);
                    if(b && b->v.tag==V_ARR && b->v.a){ srcarr=b->v; got=1; src_owned=0; }
                }
                if(!got){
                    /* source may be direct-call/var copy stmt-expr inside _ltng_v_ah(...) */
                    const char *vp = strstr(lowered,"_ltng_v_ah(");
                    if(vp && strstr(lowered,"_ltng_arr_copy(")){
                        vp += strlen("_ltng_v_ah(");
                        const char *fnend = vp; while(*fnend && (isalnum((unsigned char)*fnend)||*fnend=='_')) fnend++;
                        char fname[128]={0}; size_t fnl=(size_t)(fnend-vp); if(fnl>0 && fnl<sizeof(fname)){ memcpy(fname,vp,fnl); fname[fnl]=0; }
                        const char *ob = strchr(fnend,'(');
                        if(fname[0] && ob){
                            int depth=0; const char *qe=ob;
                            while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0){ qe++; break; } } qe++; }
                            size_t clen=(size_t)(qe-vp);
                            if(depth==0 && clen>0 && clen<4096){
                                char callbuf[4096]; memcpy(callbuf,vp,clen); callbuf[clen]=0;
                                if(is_direct_lowered_call(callbuf)){
                                    Val av = try_eval_lowered_call(rt,e,callbuf);
                                    if(rt->flow==FL_NONE && av.tag==V_ARR && av.a){ srcarr=av; got=1; src_owned=1; }
                                    else { vfree(&av); rt->flow=FL_NONE; rt->err[0]=0; }
                                }
                            }
                        }
                    }
                }
                if(got && srcarr.tag==V_ARR && srcarr.a){
                    size_t cap=64; char *out=(char*)malloc(cap); if(out){ out[0]=0; size_t ol=0;
                    for(int i=0;i<srcarr.a->n;i++){
                        char *it=vtos(&srcarr.a->v[i]); size_t il=strlen(it?it:"");
                        size_t need=ol+il+3; if(need>cap){ while(need>cap) cap*=2; char *nb=(char*)realloc(out,cap); if(!nb){ free(it); out=NULL; break; } out=nb; }
                        if(!out) break;
                        if(i>0){ out[ol++]=','; out[ol++]=' '; }
                        if(it){ memcpy(out+ol,it,il); ol+=il; out[ol]=0; free(it); }
                    }
                    if(out){
                        size_t plen=strlen("arr="); size_t tl=plen+ol+1; char *out2=(char*)malloc(tl);
                        if(out2){ memcpy(out2,"arr=",plen); memcpy(out2+plen,out,ol+1); free(out); if(src_owned) vfree(&srcarr); free(src); return Vstr(out2); }
                        free(out);
                    }}
                    if(src_owned) vfree(&srcarr);
                } else if(src_owned) vfree(&srcarr);
            }
            /* Narrow: direct-call/array-var copy + optional slice + get/pack stmt-expr. */
            if(lowered && ws(lowered)[0]=='(' && ws(lowered)[1]=='{' && strstr(lowered,"_ltng_arr_copy(") && (strstr(lowered,"__fres") || strstr(lowered,"__pgf")) && (strstr(lowered,"_ltng_v_ah(") || strstr(lowered,"_ltng_ah_pack(")) && !strstr(lowered,"_ltng_concat_dyn(")){
                Val av = Vnull(); int av_owned=0; int matched=0;
                const char *callp = strstr(lowered,"_ltng_v_ah(");
                if(callp){
                    callp += strlen("_ltng_v_ah(");
                    const char *fnend = callp; while(*fnend && (isalnum((unsigned char)*fnend)||*fnend=='_')) fnend++;
                    char fname[128]={0}; size_t fnl=(size_t)(fnend-callp); if(fnl>0 && fnl<sizeof(fname)){ memcpy(fname,callp,fnl); fname[fnl]=0; }
                    const char *ob = strchr(fnend,'(');
                    if(fname[0] && ob){
                        int depth=0; const char *qe=ob;
                        while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0){ qe++; break; } } qe++; }
                        size_t clen=(size_t)(qe-callp);
                        if(depth==0 && clen>0 && clen<4096){
                            char callbuf[4096]; memcpy(callbuf,callp,clen); callbuf[clen]=0;
                            if(is_direct_lowered_call(callbuf)){
                                av = try_eval_lowered_call(rt,e,callbuf);
                                if(rt->flow==FL_NONE && av.tag==V_ARR && av.a){ matched=1; av_owned=1; }
                                else { vfree(&av); av=Vnull(); rt->flow=FL_NONE; rt->err[0]=0; }
                            }
                        }
                    }
                }
                if(!matched){
                    /* source from existing array var: _ltng_ah_pack(NAME__ah->d, NAME__ah->len, NAME__ah->cap) */
                    const char *pk = strstr(lowered,"_ltng_ah_pack(");
                    if(pk){
                        const char *ap = pk + strlen("_ltng_ah_pack(");
                        ap=ws(ap);
                        const char *id0=ap; while(isalnum((unsigned char)*ap)||*ap=='_') ap++;
                        char aname[256]={0}; size_t an=(size_t)(ap-id0); if(an>=sizeof(aname)) an=sizeof(aname)-1; memcpy(aname,id0,an); aname[an]=0;
                        char *sfx=strstr(aname,"__ah"); if(sfx) *sfx=0;
                        Bind *b = aname[0]?env_find(e,aname):NULL;
                        if(b && b->v.tag==V_ARR && b->v.a){ av=b->v; matched=1; av_owned=0; }
                    }
                }
                if(matched && av.tag==V_ARR && av.a){
                    Val cpv = Varr();
                    for(int i=0;i<av.a->n;i++) varr_push(&cpv, vcopy(&av.a->v[i]));
                    const char *sl = strstr(lowered,"_ltng_arr_slice(");
                    if(sl){
                        const char *s1 = strstr(sl,"(int)(");
                        const char *s2 = s1?strstr(s1+6,"(int)("):NULL;
                        if(s1 && s2){
                            long long sidx = atoll(s1+6);
                            long long eidx = atoll(s2+6);
                            long long nlen = eidx - sidx;
                            Val svv = Varr();
                            if(sidx!=0 && nlen>0){
                                int si = (sidx>0)?(int)(sidx-1):(int)cpv.a->n + (int)sidx;
                                for(int k=0;k<(int)nlen;k++){ int idxi=si+k; if(idxi>=0 && idxi<cpv.a->n) varr_push(&svv, vcopy(&cpv.a->v[idxi])); }
                            }
                            vfree(&cpv); cpv = svv;
                        }
                    }
                    /* final get element? */
                    const char *gpp = strstr(lowered,"(({ int __i=(int)(");
                    int gotg=0; long long gidx=0;
                    /* only treat as element-get when the get reads from the copied temp and result is string-cstr */
                    if(gpp && (strstr(gpp,"_ltng_v_cstr(") || strstr(gpp,"_ltng_ds_new("))){
                        /* ensure this get is inside the result assignment (fres/pgf), not some other index calc */
                        const char *assign = strstr(lowered,"__fres");
                        if(!assign) assign = strstr(lowered,"__pgf");
                        if(assign && gpp > assign){
                            gidx = atoll(gpp + strlen("(({ int __i=(int)("));
                            gotg=1;
                        }
                    }
                    if(gotg){
                        long long i0 = gidx>0 ? gidx-1 : (long long)cpv.a->n + gidx;
                        if(cpv.a && i0>=0 && i0<cpv.a->n){ char *sv=vtos(&cpv.a->v[i0]); vfree(&cpv); if(av_owned) vfree(&av); free(src); return Vstr(sv?sv:""); }
                        vfree(&cpv); if(av_owned) vfree(&av); free(src); return Vstr("");
                    }
                    /* final pack/return array */
                    if(strstr(lowered,"_ltng_ah_pack(")){
                        if(av_owned) vfree(&av);
                        free(src);
                        return cpv;
                    }
                    vfree(&cpv); if(av_owned) vfree(&av);
                } else if(av_owned) { vfree(&av); }
            }
        /* Narrow: _ltng_v_cstr(DIRECT_CALL(...)) where inner call is evaluable. */
        if(lowered && strncmp(ws(lowered),"_ltng_v_cstr(",13)==0){
            const char *inner = ws(lowered) + 13;
            size_t ilen = strlen(inner);
            if(ilen>0 && inner[ilen-1]==')'){
                char innerbuf[4096]; size_t n=ilen-1; if(n>=sizeof(innerbuf)) n=sizeof(innerbuf)-1; memcpy(innerbuf,inner,n); innerbuf[n]=0;
                if(is_direct_lowered_call(innerbuf) && !strstr(innerbuf,"({")){
                    Val rv = try_eval_lowered_call(rt,e,innerbuf);
                    if(rt->flow==FL_NONE){ char *sv=vtos(&rv); vfree(&rv); free(src); return Vstr(sv?sv:""); }
                    vfree(&rv); rt->flow=FL_NONE; rt->err[0]=0;
                }
            }
        }
        /* Narrow: _ltng_v_cstr(DIRECT_CALL(...)) where inner call is evaluable. */
        if(lowered && strncmp(ws(lowered),"_ltng_v_cstr(",13)==0){
            const char *inner = ws(lowered) + 13;
            size_t ilen = strlen(inner);
            if(ilen>0 && inner[ilen-1]==')'){
                char innerbuf[4096]; size_t n=ilen-1; if(n>=sizeof(innerbuf)) n=sizeof(innerbuf)-1; memcpy(innerbuf,inner,n); innerbuf[n]=0;
                if(is_direct_lowered_call(innerbuf) && !strstr(innerbuf,"({")){
                    Val rv = try_eval_lowered_call(rt,e,innerbuf);
                    if(rt->flow==FL_NONE){ char *sv=vtos(&rv); vfree(&rv); free(src); return Vstr(sv?sv:""); }
                    vfree(&rv); rt->flow=FL_NONE; rt->err[0]=0;
                }
            }
        }
        /* Try evaluating lowered C expr via builtin call handlers (only simple call/expr forms) */
        if(lowered && strstr(lowered,"__ltng_call_indirect(")){
            const char *ci = strstr(lowered,"__ltng_call_indirect(");
            /* only handle if whole expr is (wrapper(__ltng_call_indirect(...))) */
            {
                const char *pre = lowered;
                int okpre = (ci == pre);
                if(!okpre){
                    /* allow _ltng_v_cstr( prefix */
                    if(strncmp(pre,"_ltng_v_cstr(",13)==0 && ws(pre+13)==ci) okpre=1;
                    else if(strncmp(pre,"_ltng_v_box_ret(",16)==0){ /* not simple */ okpre=0; }
                }
                if(!okpre){ /* embedded in larger expr - unsafe */ goto skip_indirect; }
            }
            const char *p2 = ci + strlen("__ltng_call_indirect(");
            p2 = ws(p2);
            /* first arg: callee (ident or string expr) */
            char callee[256]={0};
            if(*p2=='"'){
                p2++; size_t bi=0; while(*p2 && *p2!='"' && bi+1<sizeof(callee)){ if(*p2=='\\'&&p2[1]){p2++; callee[bi++]=*p2++; } else callee[bi++]=*p2++; }
                if(*p2=='"') { p2++; }
                callee[bi]=0;
            } else {
                size_t bi=0; while(*p2 && (isalnum((unsigned char)*p2)||*p2=='_') && bi+1<sizeof(callee)) callee[bi++]=*p2++;
                callee[bi]=0;
            }
            p2=ws(p2);
            /* expect , _ltng_v_null(), line, col, nargs */
            if(*p2==',') p2++;
            p2=ws(p2);
            if(strncmp(p2,"_ltng_v_null()",14)==0){
                p2+=14; p2=ws(p2);
                if(*p2==','){ p2++; (void)strtol(p2,(char**)&p2,10); p2=ws(p2); }
                if(*p2==','){ p2++; (void)strtol(p2,(char**)&p2,10); p2=ws(p2); }
                if(*p2==','){ p2++; (void)strtol(p2,(char**)&p2,10); p2=ws(p2); } /* nargs */
                /* parse remaining args */
                Val argv2[32]; int argc2=0; int ok=1;
                while(*p2 && *p2!=')' && argc2<32){
                    p2=ws(p2); if(*p2==','){ p2++; continue; } if(*p2==')') break;
                    int depth=0; const char *qe=p2;
                    while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ if(depth==0) break; depth--; } else if(*qe==',' && depth==0) break; qe++; }
                    char tmp[2048]; size_t n=(size_t)(qe-p2); if(n==0||n>=sizeof(tmp)){ ok=0; break; }
                    memcpy(tmp,p2,n); tmp[n]=0;
                    Val av=Vnull();
                    int got=0;
                    if(strstr(tmp,"_ltng_v_null()")){
                        av = try_eval_lowered_call(rt,e,tmp);
                        if(rt->flow==FL_UNSUP){ rt->flow=FL_NONE; rt->err[0]=0; vfree(&av); av=Vnull(); }
                        else got=1;
                    }
                    if(!got && strncmp(tmp,"_ltng_v_from_cstr(",18)==0){
                        const char *iq=tmp+18; iq=ws(iq);
                        if(*iq=='"'){ char buf[1024]; size_t bi=0; iq++; while(*iq&&*iq!='"'&&bi+1<sizeof(buf)){ if(*iq=='\\'&&iq[1]){iq++; char c=*iq++; if(c=='n')buf[bi++]='\n'; else if(c=='t')buf[bi++]='\t'; else buf[bi++]=c; } else buf[bi++]=*iq++; } buf[bi]=0; if(*iq=='"') iq++; iq=ws(iq); if(*iq==')'){ av=Vstr(buf); got=1; } }
                        else { const char *id0=iq; while(isalnum((unsigned char)*iq)||*iq=='_') iq++; char vn[256]={0}; size_t vl=(size_t)(iq-id0); if(vl<sizeof(vn)){ memcpy(vn,id0,vl); vn[vl]=0; } iq=ws(iq); if(*iq==')' && vn[0]){ Bind *b=env_find(e,vn); av=b?vcopy(&b->v):Vnull(); got=1; } }
                    }
                    if(!got && strncmp(tmp,"_ltng_v_int(",12)==0){ const char *iq=tmp+12; while(*iq=='('||*iq==' ') { if(strncmp(iq,"(long long)",11)==0) iq+=11; else iq++; } char *endp=NULL; long long vv=strtoll(iq,&endp,10); if(endp&&endp!=iq){ av=Vint(vv); got=1; } }
                    if(!got && (strncmp(tmp,"_ltng_v_num(",12)==0||strncmp(tmp,"_ltng_v_float(",14)==0)){ const char *iq=(tmp[9]=='n')?tmp+12:tmp+14; while(*iq=='('||*iq==' ') { if(strncmp(iq,"(double)",8)==0) iq+=8; else iq++; } char *endp=NULL; double vv=strtod(iq,&endp); if(endp&&endp!=iq){ av=Vfloat(vv); got=1; } }
                    if(!got && strncmp(tmp,"_ltng_v_string(",15)==0){ const char *iq=tmp+15; iq=ws(iq); if(*iq=='"'){ char buf[1024]; size_t bi=0; iq++; while(*iq&&*iq!='"'&&bi+1<sizeof(buf)){ if(*iq=='\\'&&iq[1]){iq++; char c=*iq++; if(c=='n')buf[bi++]='\n'; else if(c=='t')buf[bi++]='\t'; else buf[bi++]=c; } else buf[bi++]=*iq++; } buf[bi]=0; av=Vstr(buf); got=1; } else { const char *id0=iq; while(isalnum((unsigned char)*iq)||*iq=='_') iq++; char vn[256]={0}; size_t vl=(size_t)(iq-id0); if(vl<sizeof(vn)){ memcpy(vn,id0,vl); vn[vl]=0; } if(vn[0]){ Bind *b=env_find(e,vn); av=b?vcopy(&b->v):Vstr(""); got=1; } } }
                    if(!got && strncmp(tmp,"_ltng_v_bool(",13)==0){ const char *iq=tmp+13; iq=ws(iq); if(*iq=='1') {av=Vbool(1); got=1;} else if(*iq=='0'){av=Vbool(0); got=1;} }
                    if(!got && strcmp(tmp,"_ltng_v_null()")==0){ av=Vnull(); got=1; }
                    if(!got){
                        const char *ep=tmp; av=eval_expr_p(rt,e,&ep); ep=ws(ep);
                        if(!(rt->flow==FL_NONE && (*ep==0||ep==tmp+n))){ vfree(&av); rt->flow=FL_NONE; rt->err[0]=0; ok=0; break; }
                        got=1;
                    }
                    argv2[argc2++]=av; p2=qe;
                }
                if(ok){
                    /* resolve callee */
                    const char *fname2 = callee;
                    Bind *cb = env_find(e, callee);
                    if(cb && cb->v.tag==V_STR && cb->v.s) fname2 = cb->v.s;
                    char fnbase2[256]; memset(fnbase2,0,sizeof(fnbase2)); const char *capseg2=NULL;
                    { const char *sep=fname2?strchr(fname2,'\001'):NULL; if(sep){ size_t bl=(size_t)(sep-fname2); if(bl>=sizeof(fnbase2)) bl=sizeof(fnbase2)-1; memcpy(fnbase2,fname2,bl); fnbase2[bl]=0; capseg2=sep+1; fname2=fnbase2; } }
                    /* call function */
                    ASTNode *fn = find_func(rt,fname2);
                    if(fn){
                        Env *local=env_new(e);
                        if(capseg2) bind_captures(local, capseg2);
                        int pi=0;
                        for(ASTNode*ppar=fn->params; ppar; ppar=ppar->next){
                            const char*pn=(ppar->name&&ppar->name[0])?ppar->name:((ppar->for_var&&ppar->for_var[0])?ppar->for_var:"");
                            int isrest = ppar->is_variadic_rest || (fn->is_variadic && fn->variadic_name && pn && strcmp(pn, fn->variadic_name)==0);
                            if(isrest){ Val arr=Varr(); for(int k=pi;k<argc2;k++) varr_push(&arr, vcopy(&argv2[k])); env_def(local,pn,arr,0,0); pi=argc2; }
                            else if(pi<argc2){ Val pv=vcopy(&argv2[pi]); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); pi++; }
                            else if(ppar->value&&ppar->value[0]) { Val pv=eval_expr(rt,e,ppar->value); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); }
                            else env_def(local,pn,Vnull(),0,0);
                        }
                        if(fn->is_variadic && fn->variadic_name && fn->variadic_name[0] && !env_find_local(local, fn->variadic_name)){
                            Val arr=Varr(); int fixed=0; for(ASTNode*pp=fn->params; pp; pp=pp->next){ if(pp->is_variadic_rest) break; fixed++; }
                            for(int k=fixed;k<argc2;k++) varr_push(&arr, vcopy(&argv2[k]));
                            env_def(local, fn->variadic_name, arr, 0, 0);
                        }
                        const char *prev_func = rt->cur_func; rt->cur_func = fname2;
                        int cl=0,cc=0; lowered_line_col(lowered,&cl,&cc); int prev_depth=rt->trace_depth; trace_push(rt,fname2,(cl>0?cl:rt->cur_line),(cc>0?cc:rt->cur_col));
                        exec_list(rt,local,fn->body);
                        rt->trace_depth=prev_depth;
                        rt->cur_func = prev_func;
                        Val rv = Vstr("");
                        if(rt->flow==FL_RET){ vfree(&rv); rv=vcopy(&rt->ret); rt->flow=FL_NONE; vfree(&rt->ret); rt->ret=Vnull(); }
                        env_free(local);
                        for(int i=0;i<argc2;i++) vfree(&argv2[i]);
                        free(src); return rv;
                    }
                    /* builtin/unknown indirect callee: fall through to normal/fallback */
                }
                for(int i=0;i<argc2;i++) vfree(&argv2[i]);
            }
            /* fall through to normal handling */
        }
        skip_indirect:
        if(lowered && is_direct_lowered_call(lowered) && !strstr(lowered,"({")){
            Val r = try_eval_lowered_call(rt,e,lowered);
            if(rt->flow!=FL_UNSUP){ free(src); return r; }
            /* can't safely unwrap whole expression; avoid recursive metadata parsing (nfr self-ref segfault) */
            vfree(&r);
            rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered expr"); free(src); return Vnull();
        }
        if(lowered[0]=='(' && lowered[1]=='{'){
            /* variadic call stmt-expr pattern: builds __rv array then calls fname(_ltng_v_null(), line, col, __rn, (const char**)__rv) */
            const char *callm = strstr(lowered, "_ltng_v_null()");
            if(callm && strstr(lowered, "__rn") && strstr(lowered, "__rv")){
                /* extract function name */
                const char *lp = callm; while(lp>lowered && lp[-1]==' ') lp--;
                if(lp>lowered && lp[-1]=='('){
                    const char *fnend = lp-1; const char *fnstart=fnend;
                    while(fnstart>lowered && (isalnum((unsigned char)fnstart[-1])||fnstart[-1]=='_')) fnstart--;
                    char fname2[128]={0}; size_t fnl=(size_t)(fnend-fnstart); if(fnl<sizeof(fname2)){ memcpy(fname2,fnstart,fnl); fname2[fnl]=0; }
                    if(fname2[0] && strncmp(fname2,"_ltng_",6)!=0){
                        /* collect args from _ltng_ds_fmt("%s", _ltng_v_cstr( ... )) segments */
                        Val vargs[64]; int vargc=0; int okv=1;
                        const char *scan = lowered;
                        while((scan = strstr(scan, "_ltng_ds_fmt(\"%s\", _ltng_v_cstr(")) != NULL && vargc < 64){
                            const char *inner = scan + strlen("_ltng_ds_fmt(\"%s\", _ltng_v_cstr(");
                            /* find matching close paren of _ltng_v_cstr(...) */
                            int depth=1; const char *qe=inner;
                            while(*qe && depth>0){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0) break; } qe++; }
                            if(*qe==')'){
                                char tmp[1024]; size_t tn=(size_t)(qe-inner); if(tn>=sizeof(tmp)) tn=sizeof(tmp)-1; memcpy(tmp,inner,tn); tmp[tn]=0;
                                Val av=Vnull(); int got=0;
                                if(strncmp(tmp,"_ltng_v_int(",12)==0){ const char *iq=tmp+12; while(*iq=='('||*iq==' ') { if(strncmp(iq,"(long long)",11)==0) iq+=11; else iq++; } char *endp=NULL; long long vv=strtoll(iq,&endp,10); if(endp&&endp!=iq){ av=Vint(vv); got=1; } }
                                else if(strncmp(tmp,"_ltng_v_num(",12)==0||strncmp(tmp,"_ltng_v_float(",14)==0){ const char *iq=(tmp[9]=='n')?tmp+12:tmp+14; while(*iq=='('||*iq==' ') { if(strncmp(iq,"(double)",8)==0) iq+=8; else iq++; } char *endp=NULL; double vv=strtod(iq,&endp); if(endp&&endp!=iq){ av=Vfloat(vv); got=1; } }
                                else if(strncmp(tmp,"_ltng_v_from_cstr(",18)==0||strncmp(tmp,"_ltng_v_from_cstr_dyn(",22)==0){ const char *iq=tmp + ((tmp[18]=='d')?22:18); iq=ws(iq); if(*iq=='"'){ char buf[1024]; size_t bi=0; iq++; while(*iq&&*iq!='"'&&bi+1<sizeof(buf)){ if(*iq=='\\'&&iq[1]){iq++; char c=*iq++; if(c=='n')buf[bi++]='\n'; else if(c=='t')buf[bi++]='\t'; else buf[bi++]=c; } else buf[bi++]=*iq++; } buf[bi]=0; av=Vstr(buf); got=1; } else { const char *id0=iq; while(isalnum((unsigned char)*iq)||*iq=='_') iq++; char vn[256]={0}; size_t vl=(size_t)(iq-id0); if(vl<sizeof(vn)){ memcpy(vn,id0,vl); vn[vl]=0; } if(vn[0]){ Bind *b=env_find(e,vn); av=b?vcopy(&b->v):Vnull(); got=1; } } }
                                else if(strncmp(tmp,"_ltng_v_string(",15)==0){ const char *iq=tmp+15; iq=ws(iq); if(*iq=='"'){ char buf[1024]; size_t bi=0; iq++; while(*iq&&*iq!='"'&&bi+1<sizeof(buf)){ if(*iq=='\\'&&iq[1]){iq++; char c=*iq++; if(c=='n')buf[bi++]='\n'; else if(c=='t')buf[bi++]='\t'; else buf[bi++]=c; } else buf[bi++]=*iq++; } buf[bi]=0; av=Vstr(buf); got=1; } }
                                if(!got){ const char *ep=tmp; av=eval_expr_p(rt,e,&ep); ep=ws(ep); if(rt->flow==FL_NONE && (*ep==0||ep==tmp+tn)) got=1; else { vfree(&av); rt->flow=FL_NONE; rt->err[0]=0; okv=0; break; } }
                                vargs[vargc++]=av;
                                scan = qe+1;
                            } else { okv=0; break; }
                        }
                        /* Never run a variadic call with partially extracted args. */
                        if(okv && vargc != count_vfmt_segments(lowered)) okv=0;
                        if(okv){
                            ASTNode *fn = find_func(rt,fname2);
                            if(fn){
                                Env *local=env_new(e);
                                int pi=0;
                                for(ASTNode*ppar=fn->params; ppar; ppar=ppar->next){
                                    const char*pn=(ppar->name&&ppar->name[0])?ppar->name:((ppar->for_var&&ppar->for_var[0])?ppar->for_var:"");
                                    int isrest = ppar->is_variadic_rest || (fn->is_variadic && fn->variadic_name && pn && strcmp(pn, fn->variadic_name)==0);
                                    if(isrest){ Val arr=Varr(); for(int k=pi;k<vargc;k++) varr_push(&arr, vcopy(&vargs[k])); env_def(local,pn,arr,0,0); pi=vargc; }
                                    else if(pi<vargc){ Val pv=vcopy(&vargs[pi]); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); pi++; }
                                    else if(ppar->value&&ppar->value[0]) { Val pv=eval_expr(rt,e,ppar->value); bind_obj_fields_flat(local,pn,&pv,0); env_def(local,pn,pv,0,0); }
                                    else env_def(local,pn,Vnull(),0,0);
                                }
                                if(fn->is_variadic && fn->variadic_name && fn->variadic_name[0] && !env_find_local(local, fn->variadic_name)){
                                    Val arr=Varr(); int fixed=0; for(ASTNode*pp=fn->params; pp; pp=pp->next){ if(pp->is_variadic_rest) break; fixed++; }
                                    for(int k=fixed;k<vargc;k++) varr_push(&arr, vcopy(&vargs[k]));
                                    env_def(local, fn->variadic_name, arr, 0, 0);
                                }
                                exec_list(rt,local,fn->body);
                                Val rv=Vstr("");
                                if(rt->flow==FL_RET){ vfree(&rv); rv=vcopy(&rt->ret); rt->flow=FL_NONE; vfree(&rt->ret); rt->ret=Vnull(); }
                            coerce_return_type(fn, &rv);
                                env_free(local);
                                for(int i=0;i<vargc;i++) vfree(&vargs[i]);
                                free(src); return rv;
                            }
                        }
                        for(int i=0;i<vargc;i++) vfree(&vargs[i]);
                    }
                }
            }
            /* Narrow: copy of an indexed nested array as a stmt-expr.
             * Native creates a fresh _ltng_ah via _ltng_ah_new_copy and boxes its
             * pointer as "__ltng_ah:PTR", which the interpreter cannot unbox;
             * materialize an independent V_ARR copy of the source element instead. */
            if(lowered[0]=='(' && lowered[1]=='{' &&
               strstr(lowered,"int __i0 = (int)(") && strstr(lowered,"_ltng_arr_get(") &&
               strstr(lowered,"_ltng_ah_new_copy(") && strstr(lowered,"_ltng_ds_setfmt(&__r,\"__ltng_ah:") &&
               strstr(lowered,"_ltng_arena_push(__r);")){
                Val el=Vnull();
                if(eval_indexed_nested_arr_elem(rt,e,lowered,&el)){
                    Val cp=Varr();
                    for(int k=0;k<el.a->n;k++) varr_push(&cp, vcopy(&el.a->v[k]));
                    vfree(&el); free(src); return cp;
                }
                vfree(&el);
            }
            /* Narrow: length of an indexed nested array: __r=__ah?__ah->len:0; __r; */
            if(lowered[0]=='(' && lowered[1]=='{' &&
               strstr(lowered,"int __i0 = (int)(") && strstr(lowered,"_ltng_arr_get(") &&
               strstr(lowered,"int __r=__ah?__ah->len:0;")){
                Val el=Vnull();
                if(eval_indexed_nested_arr_elem(rt,e,lowered,&el)){
                    long long n=el.a->n; vfree(&el); free(src); return Vint(n);
                }
                vfree(&el);
            }
            /* Narrow: mutating method on an indexed nested array (writeback stmt-expr). */
            if(lowered[0]=='(' && lowered[1]=='{' && strstr(lowered,"_ltng_arr_writeback_ah(")){
                Val mv=Vnull();
                if(eval_indexed_nested_arr_mut(rt,e,lowered,&mv)){ free(src); return mv; }
                vfree(&mv);
            }
            /* _ltng_ds_setfmt string interpolation */
            if(strstr(lowered,"_ltng_ds_setfmt(")){
                char *sf=strstr(lowered,"_ltng_ds_setfmt(");
                const char *fmtq=strchr(sf,'"');
                if(fmtq){
                    char fmt[64]={0}; fmtq++; size_t fi=0; while(*fmtq && *fmtq!='"' && fi+1<sizeof(fmt)) fmt[fi++]=*fmtq++;
                    if(*fmtq=='"'){
                        fmtq++;
                        const char *arg=fmtq; while(*arg && *arg!=',') arg++; if(*arg==',') arg++;
                        arg=ws(arg);
                        const char *ap=arg; Val av=eval_expr_p(rt,e,&ap);
                        char outb[256];
                        if(strstr(fmt,"%lld") || strstr(fmt,"%ld")) snprintf(outb,sizeof(outb), fmt, (long long)vtoi(&av));
                        else if(strstr(fmt,"%d")) snprintf(outb,sizeof(outb), fmt, (int)vtoi(&av));
                        else if(strstr(fmt,"%s")) { char *ss=vtos(&av); snprintf(outb,sizeof(outb), fmt, ss?ss:""); free(ss); }
                        else snprintf(outb,sizeof(outb), fmt, vton(&av));
                        vfree(&av); free(src); return Vstr(outb);
                    }
                }
            }
            /* unbox a boxed array (var or flattened object field) and read its length */
            if(strstr(lowered,"_ltng_ah_unbox(") && strstr(lowered,"__ah->len")){
                Val mv=Vnull(); int mr=eval_unbox_len_read(rt,e,lowered,&mv);
                if(mr==1){ free(src); return mv; }
            }
            /* unbox a boxed array (var or flattened object field) and read one element */
            if(strstr(lowered,"_ltng_ah_unbox(")){
                Val mv=Vnull(); int mr=eval_unbox_elem_read(rt,e,lowered,&mv);
                if(mr==-1){ free(src); return Vnull(); }
                if(mr==1){ free(src); return mv; }
            }
            /* plain array get: a single, pure stmt-expr that is the whole
             * lowered expression. Embedded/larger expressions (for example
             * _ltng_add_sn(out, ({...})) or compound arithmetic) are left to
             * the generic expression parser. */
            if(strstr(lowered,"_ltng_arr_get(") && stmt_expr_span(lowered,NULL) &&
               count_substr(lowered,"_ltng_arr_get(")==1 && arr_get_bodies_pure(lowered)){
                char *ag=strstr(lowered,"_ltng_arr_get(");
                const char *ap2=ag + strlen("_ltng_arr_get(");
                ap2=ws(ap2);
                const char *id0=ap2; while(isalnum((unsigned char)*ap2)||*ap2=='_') ap2++;
                char aname[256]={0}; size_t an=(size_t)(ap2-id0); if(an>=sizeof(aname)) an=sizeof(aname)-1; memcpy(aname,id0,an); aname[an]='\0';
                char *sfx=strstr(aname,"__ah"); if(sfx) *sfx=0;
                long long idx=0;
                int ir=eval_i0_from_body(rt,e,lowered,&idx);
                if(ir<0){ free(src); return Vnull(); } /* preserve catchable error */
                if(ir>0){
                    Bind *b=env_find(e,aname);
                    if(b && b->v.tag==V_ARR && b->v.a && idx!=0){
                        long long n=b->v.a->n;
                        long long i0 = idx>0?idx-1:n+idx;
                        if(i0>=0 && i0<n){ Val rv=vcopy(&b->v.a->v[i0]); Val out=Vnull(); int ar=apply_arr_get_objfield_suffix(rt, lowered, &rv, &out); if(ar!=0){ vfree(&rv); free(src); return out; } free(src); return rv; }
                        /* out of bounds: native arr_get returns ""/0 depending on context */
                        if(lowered && (strstr(lowered,"atoll(") || strstr(lowered,"atof("))){
                            int isf = (strstr(lowered,"atof(")!=NULL);
                            free(src); return isf?Vfloat(0.0):Vint(0);
                        }
                        free(src); return Vstr("");
                    }
                    if(idx==0 && b && b->v.tag==V_ARR){
                        free(src); rt_throw(rt,"Error","Array index 0 is invalid (1-based indexing)",0,0); return Vnull();
                    }
                } else {
                    Val mv=Vnull(); int mr=eval_multidim_arr_get(rt,e,lowered,&mv);
                    if(mr==-1){ free(src); return Vnull(); }
                    if(mr==1){ free(src); return mv; }
                }
            }
            /* tochar stmt-expr: _ltng_ds_fmt("%c", (char)(int)(...)) */
            if(strstr(lowered,"_ltng_ds_fmt(\"%c\"")){
                char *cf=strstr(lowered,"_ltng_ds_fmt(\"%c\"");
                const char *ap=cf + strlen("_ltng_ds_fmt(\"%c\"");
                ap=ws(ap); if(*ap==',') ap++; ap=ws(ap);
                while(strncmp(ap,"(char)",6)==0 || strncmp(ap,"(int)",5)==0 || strncmp(ap,"(long long)",11)==0){ if(strncmp(ap,"(long long)",11)==0) ap+=11; else if(strncmp(ap,"(char)",6)==0) ap+=6; else ap+=5; ap=ws(ap); }
                Val vv=eval_expr_p(rt,e,&ap);
                if(rt->flow==FL_NONE){ char outc[2]={(char)vtoi(&vv),0}; vfree(&vv); free(src); return Vstr(outc); }
                vfree(&vv); rt->flow=FL_NONE; rt->err[0]=0;
            }
            /* Narrow: stmt-expr that computes a callee name via a direct lowered call,
             * then performs a single indirect call with that callee and returns cstr result.
             * Pattern: ({ ... __ctN = _ltng_ds_fmt("%s",_ltng_v_cstr(CALL(...))); ... __ltng_call_indirect(__ctN, _ltng_v_null(), l,c,nargs, ...) ... }) */
            if(lowered[0]=='(' && lowered[1]=='{' && strstr(lowered,"__ltng_call_indirect(") &&
               !strstr(lowered,"_ltng_arr_") && !strstr(lowered,"_ltng_ah_") && !strstr(lowered,"_ltng_obj_") &&
               count_substr(lowered,"__ltng_call_indirect(")==1){
                const char *ctas = strstr(lowered, "_ltng_v_cstr(");
                /* find the callee-producing call: _ltng_v_cstr(mk(_ltng_v_null(), ...)) */
                Val calleev=Vnull(); int gotcallee=0;
                while(ctas){
                    /* try to parse a direct lowered call inside this _ltng_v_cstr */
                    const char *inner = ctas + strlen("_ltng_v_cstr(");
                    inner = ws(inner);
                    if(strstr(inner,"_ltng_v_null()") && is_direct_lowered_call(inner)){
                        Val rv = try_eval_lowered_call(rt,e,inner);
                        if(rt->flow==FL_NONE){
                            calleev = rv; gotcallee=1; break;
                        }
                        vfree(&rv); rt->flow=FL_NONE; rt->err[0]=0;
                    }
                    ctas = strstr(ctas+1, "_ltng_v_cstr(");
                }
                if(gotcallee){
                    char *callee_name = vtos(&calleev); vfree(&calleev);
                    /* build indirect call string with literal callee */
                    const char *ic = strstr(lowered, "__ltng_call_indirect(");
                    /* parse the indirect call by replacing first arg token with "callee_name" */
                    if(ic && callee_name){
                        /* extract args after callee ident/expr */
                        const char *p2 = ic + strlen("__ltng_call_indirect(");
                        p2 = ws(p2);
                        /* skip existing callee arg (identifier like __ct0) */
                        if(*p2=='"'){ p2++; while(*p2 && *p2!='"'){ if(*p2=='\\'&&p2[1]) p2+=2; else p2++; } if(*p2=='"') p2++; }
                        else { while(*p2 && (isalnum((unsigned char)*p2)||*p2=='_')) p2++; }
                        /* p2 now at comma before _ltng_v_null() */
                        char callbuf[4096];
                        snprintf(callbuf,sizeof(callbuf),"__ltng_call_indirect(\"%s\"%s", callee_name, p2);
                        /* trim trailing stmt-expr junk after closing paren of indirect call */
                        /* find matching close paren */
                        int depth=0; char *qe=callbuf;
                        while(*qe){ if(*qe=='(') depth++; else if(*qe==')'){ depth--; if(depth==0){ qe[1]=0; break; } } qe++; }
                        Val rv2=Vnull(); ASTNode *cfn=NULL;
                        int irc = try_eval_indirect_call_expr(rt,e,callbuf,&rv2,&cfn);
                        if(irc==1){ box_like_native(&rv2, fn_return_hint(cfn)); free(callee_name); free(src); return rv2; }
                        if(irc<0){ free(callee_name); free(src); return Vnull(); }
                        vfree(&rv2);
                    }
                    free(callee_name);
                } else {
                    vfree(&calleev);
                }
            }
            /* Narrow: length/element read of an array-returning lowered call via ah unpack.
             * Pattern: ({ ... _ltng_ah_box(_ltng_v_ah(CALL(...))) ... _ltng_ah_unpack(...) ... }) */
            if(strstr(lowered,"_ltng_ah_unpack(") && strstr(lowered,"_ltng_v_ah(") && strstr(lowered,"_ltng_ah_box(")){
                const char *vah = strstr(lowered,"_ltng_v_ah(");
                if(vah){
                    const char *inner = vah + strlen("_ltng_v_ah(");
                    if(is_direct_lowered_call(inner)){
                        Val rv = try_eval_lowered_call(rt,e,inner);
                        if(rt->flow==FL_NONE){
                            int has_get = !!strstr(lowered,"_ltng_arr_get(");
                            int has_mut = !!(strstr(lowered,"_ltng_arr_push") || strstr(lowered,"_ltng_arr_set") || strstr(lowered,"_ltng_arr_remove") || strstr(lowered,"_ltng_arr_insert") || strstr(lowered,"_ltng_arr_sort") || strstr(lowered,"_ltng_arr_reverse") || strstr(lowered,"_ltng_arr_pop(") || strstr(lowered,"_ltng_arr_pop_index("));
                            int has_slice = !!strstr(lowered,"_ltng_arr_slice(");
                            int has_copy = !!strstr(lowered,"_ltng_arr_copy(");
                            /* length result: copy-to-temp then retbuf_fmt("%d", __tlN) or direct ->len */
                            if(!has_get && !has_mut && !has_slice && (strstr(lowered,"->len") || strstr(lowered,"__tl")) && (strstr(lowered,"_ltng_retbuf_fmt(\"%d\"") || strstr(lowered,"->len"))){
                                long long nlen = (rv.tag==V_ARR && rv.a) ? (long long)rv.a->n : 0;
                                vfree(&rv); free(src); return Vint(nlen);
                            }
                            /* element read: _ltng_arr_get(__ah0->d, __ah0->len, IDX) */
                            if(has_get && !has_mut && !has_slice && !has_copy && rv.tag==V_ARR && rv.a){
                                const char *ag = strstr(lowered,"_ltng_arr_get(");
                                if(ag){
                                    /* args: (d, len, idx) - skip first two args */
                                    const char *ap = ag + strlen("_ltng_arr_get(");
                                    int depth=0; int argi=0; const char *arg2=NULL;
                                    for(const char *q=ap; *q; q++){
                                        if(*q=='(') depth++;
                                        else if(*q==')'){ if(depth==0) break; depth--; }
                                        else if(*q==',' && depth==0){ argi++; if(argi==2){ arg2=q+1; break; } }
                                    }
                                    if(arg2){
                                        const char *ep=ws(arg2);
                                        Val iv = eval_expr_p(rt,e,&ep);
                                        if(rt->flow==FL_NONE){
                                            long long idx=vtoi(&iv); vfree(&iv);
                                            long long i0 = idx>0?idx-1:(long long)rv.a->n+idx;
                                            if(idx!=0 && i0>=0 && i0<rv.a->n){ Val outv=vcopy(&rv.a->v[i0]); vfree(&rv); free(src); return outv; }
                                        } else { vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0; }
                                    }
                                }
                            }
                            vfree(&rv);
                        } else { vfree(&rv); rt->flow=FL_NONE; rt->err[0]=0; }
                    }
                }
            }
            /* Narrow: obj-field array pop() as expression (mutates unboxed ah). */
            if(lowered[0]=='(' && lowered[1]=='{' && strstr(lowered,"_ltng_ah_unbox(") && strstr(lowered,"_ltng_arr_pop(") && !strstr(lowered,"_ltng_arr_pop_index(") &&
               !strstr(lowered,"_ltng_arr_push") && !strstr(lowered,"_ltng_arr_copy(") && !strstr(lowered,"_ltng_arr_slice(") && !strstr(lowered,"_ltng_arr_set") && !strstr(lowered,"_ltng_arr_insert") && !strstr(lowered,"_ltng_arr_remove") && !strstr(lowered,"_ltng_arr_sort") && !strstr(lowered,"_ltng_arr_reverse")){
                const char *unb = strstr(lowered,"_ltng_ah_unbox(");
                if(unb){
                    unb += strlen("_ltng_ah_unbox(");
                    char aname[256]={0}; size_t ai=0; while(unb[ai] && unb[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=unb[ai]; ai++; } aname[ai]=0;
                    Bind *b = aname[0]?env_find(e,aname):NULL;
                    if(b && b->v.tag==V_ARR && b->v.a){
                        Val rv = Vnull();
                        if(b->v.a->n>0){ b->v.a->n--; rv = b->v.a->v[b->v.a->n]; b->v.a->v[b->v.a->n]=Vnull(); }
                        free(src);
                        return rv;
                    }
                }
            }
            /* Narrow: obj-field array pop(index) as expression (mutates unboxed ah). */
            if(lowered[0]=='(' && lowered[1]=='{' && strstr(lowered,"_ltng_ah_unbox(") && strstr(lowered,"_ltng_arr_pop_index(") &&
               !strstr(lowered,"_ltng_arr_push") && !strstr(lowered,"_ltng_arr_copy(") && !strstr(lowered,"_ltng_arr_slice(") && !strstr(lowered,"_ltng_arr_set") && !strstr(lowered,"_ltng_arr_insert") && !strstr(lowered,"_ltng_arr_remove") && !strstr(lowered,"_ltng_arr_sort") && !strstr(lowered,"_ltng_arr_reverse")){
                const char *unb = strstr(lowered,"_ltng_ah_unbox(");
                const char *popi = strstr(lowered,"_ltng_arr_pop_index(");
                if(unb && popi){
                    unb += strlen("_ltng_ah_unbox(");
                    char aname[256]={0}; size_t ai=0; while(unb[ai] && unb[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=unb[ai]; ai++; } aname[ai]=0;
                    Bind *b = aname[0]?env_find(e,aname):NULL;
                    /* parse 3rd arg of pop_index(d,&len, IDX) */
                    const char *ap = popi + strlen("_ltng_arr_pop_index(");
                    int depth=0, argi=0; const char *arg2=NULL;
                    for(const char *q=ap; *q; q++){ if(*q=='(') depth++; else if(*q==')'){ if(depth==0) break; depth--; } else if(*q==',' && depth==0){ argi++; if(argi==2){ arg2=q+1; break; } } }
                    if(b && b->v.tag==V_ARR && b->v.a && arg2){
                        const char *ep=ws(arg2); Val iv=eval_expr_p(rt,e,&ep);
                        if(rt->flow==FL_NONE){
                            long long idx=vtoi(&iv); vfree(&iv);
                            long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
                            if(idx!=0 && i0>=0 && i0<b->v.a->n){
                                Val rv = b->v.a->v[i0];
                                memmove(&b->v.a->v[i0], &b->v.a->v[i0+1], (size_t)(b->v.a->n-i0-1)*sizeof(Val));
                                b->v.a->n--; b->v.a->v[b->v.a->n]=Vnull();
                                free(src); return rv;
                            }
                            /* out of range -> empty string like native */
                            free(src); return Vstr("");
                        } else { vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0; }
                    }
                }
            }
            /* Narrow: obj-field array contains/indexof as expression. */
            if(lowered[0]=='(' && lowered[1]=='{' && strstr(lowered,"_ltng_ah_unbox(") && (strstr(lowered,"_ltng_arr_contains(") || strstr(lowered,"_ltng_arr_indexof(")) &&
               !strstr(lowered,"_ltng_arr_push") && !strstr(lowered,"_ltng_arr_pop(") && !strstr(lowered,"_ltng_arr_copy(") && !strstr(lowered,"_ltng_arr_slice(") && !strstr(lowered,"_ltng_arr_set") && !strstr(lowered,"_ltng_arr_insert") && !strstr(lowered,"_ltng_arr_remove") && !strstr(lowered,"_ltng_arr_sort") && !strstr(lowered,"_ltng_arr_reverse")){
                const char *unb = strstr(lowered,"_ltng_ah_unbox(");
                const char *cf = strstr(lowered,"_ltng_arr_contains(");
                const char *ixf = strstr(lowered,"_ltng_arr_indexof(");
                const char *fn = cf ? cf : ixf;
                int is_contains = (cf && (!ixf || cf < ixf));
                if(!is_contains && ixf) fn = ixf;
                if(unb && fn){
                    unb += strlen("_ltng_ah_unbox(");
                    char aname[256]={0}; size_t ai=0; while(unb[ai] && unb[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=unb[ai]; ai++; } aname[ai]=0;
                    Bind *b = aname[0]?env_find(e,aname):NULL;
                    /* extract search value from common fmt patterns */
                    char needle[256]={0}; int gotneedle=0;
                    const char *fmt = strstr(lowered,"_ltng_ds_fmt(");
                    if(fmt){
                        if(strstr(fmt,"\"%lld\"")){
                            const char *ll = strstr(fmt,"(long long)(");
                            if(ll){ ll += strlen("(long long)("); const char *ep=ll; Val vv=eval_expr_p(rt,e,&ep); if(rt->flow==FL_NONE){ char *s=vtos(&vv); snprintf(needle,sizeof(needle),"%s",s?s:""); free(s); vfree(&vv); gotneedle=1; } else { vfree(&vv); rt->flow=FL_NONE; rt->err[0]=0; } }
                        } else if(strstr(fmt,"\"%g\"")){
                            const char *db = strstr(fmt,"(double)(");
                            if(db){ db += strlen("(double)("); const char *ep=db; Val vv=eval_expr_p(rt,e,&ep); if(rt->flow==FL_NONE){ char *s=vtos(&vv); snprintf(needle,sizeof(needle),"%s",s?s:""); free(s); vfree(&vv); gotneedle=1; } else { vfree(&vv); rt->flow=FL_NONE; rt->err[0]=0; } }
                        } else if(strstr(fmt,"\"%s\"")){
                            const char *sp = strstr(fmt,"\"%s\",");
                            if(sp){ sp += 5; sp=ws(sp); Val vv=eval_expr_p(rt,e,&sp); if(rt->flow==FL_NONE){ char *s=vtos(&vv); snprintf(needle,sizeof(needle),"%s",s?s:""); free(s); vfree(&vv); gotneedle=1; } else { vfree(&vv); rt->flow=FL_NONE; rt->err[0]=0; } }
                        }
                    }
                    if(b && b->v.tag==V_ARR && b->v.a && gotneedle){
                        int found = 0; long long idx0 = -1;
                        for(int i=0;i<b->v.a->n;i++){ char *sv=vtos(&b->v.a->v[i]); int eq=(sv && strcmp(sv,needle)==0); free(sv); if(eq){ found=1; idx0=i; break; } }
                        free(src);
                        if(is_contains) return Vbool(found);
                        return Vint(found ? (idx0+1) : -1);
                    }
                }
            }
            /* Narrow: obj-field array copy() as expression returning ah-pack handle. */
            if(lowered[0]=='(' && lowered[1]=='{' && strstr(lowered,"_ltng_ah_unbox(") && strstr(lowered,"_ltng_arr_copy(") && strstr(lowered,"_ltng_ah_pack(") &&
               !strstr(lowered,"_ltng_arr_slice(") && !strstr(lowered,"_ltng_arr_push") && !strstr(lowered,"_ltng_arr_pop") && !strstr(lowered,"_ltng_arr_set") && !strstr(lowered,"_ltng_arr_insert") && !strstr(lowered,"_ltng_arr_remove") && !strstr(lowered,"_ltng_arr_sort") && !strstr(lowered,"_ltng_arr_reverse")){
                const char *unb = strstr(lowered,"_ltng_ah_unbox(");
                if(unb){
                    unb += strlen("_ltng_ah_unbox(");
                    char aname[256]={0}; size_t ai=0; while(unb[ai] && unb[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=unb[ai]; ai++; } aname[ai]=0;
                    Bind *b = aname[0]?env_find(e,aname):NULL;
                    if(b && b->v.tag==V_ARR && b->v.a){
                        Val out = Varr();
                        for(int i=0;i<b->v.a->n;i++) varr_push(&out, vcopy(&b->v.a->v[i]));
                        free(src); return out;
                    }
                }
            }
            /* Narrow: obj-field array slice() as expression returning ah-pack handle. */
            if(lowered[0]=='(' && lowered[1]=='{' && strstr(lowered,"_ltng_ah_unbox(") && strstr(lowered,"_ltng_arr_slice(") && strstr(lowered,"_ltng_ah_pack(") &&
               !strstr(lowered,"_ltng_arr_push") && !strstr(lowered,"_ltng_arr_pop") && !strstr(lowered,"_ltng_arr_set") && !strstr(lowered,"_ltng_arr_insert") && !strstr(lowered,"_ltng_arr_remove") && !strstr(lowered,"_ltng_arr_sort") && !strstr(lowered,"_ltng_arr_reverse")){
                const char *unb = strstr(lowered,"_ltng_ah_unbox(");
                const char *sl = strstr(lowered,"_ltng_arr_slice(");
                if(unb && sl){
                    unb += strlen("_ltng_ah_unbox(");
                    char aname[256]={0}; size_t ai=0; while(unb[ai] && unb[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=unb[ai]; ai++; } aname[ai]=0;
                    Bind *b = aname[0]?env_find(e,aname):NULL;
                    /* parse slice args: (d,len,(int)(S),(int)(E), &dd,&dl,&dc) */
                    const char *ap = sl + strlen("_ltng_arr_slice(");
                    int depth=0, argi=0; const char *arg2=NULL; const char *arg3=NULL;
                    for(const char *q=ap; *q; q++){ if(*q=='(') depth++; else if(*q==')'){ if(depth==0) break; depth--; } else if(*q==',' && depth==0){ argi++; if(argi==2) arg2=q+1; if(argi==3){ arg3=q+1; break; } } }
                    if(b && b->v.tag==V_ARR && b->v.a && arg2 && arg3){
                        const char *e2=ws(arg2); Val sv=eval_expr_p(rt,e,&e2);
                        const char *e3=ws(arg3); Val ev=eval_expr_p(rt,e,&e3);
                        if(rt->flow==FL_NONE){
                            long long sidx=vtoi(&sv); long long eidx=vtoi(&ev); vfree(&sv); vfree(&ev);
                            long long n=(long long)b->v.a->n;
                            /* mirror native slice: 1-based, end is 0-based exclusive after conversion; n=end-start */
                            if(sidx>0) sidx=sidx-1; else if(sidx<0) sidx=n+sidx;
                            if(eidx>0) eidx=eidx-1; else if(eidx<0) eidx=n+eidx;
                            if(sidx<0) sidx=0;
                            if(eidx<0) eidx=0;
                            if(eidx>n) eidx=n;
                            if(sidx>n) sidx=n;
                            if(sidx>eidx) sidx=eidx;
                            Val out=Varr();
                            for(long long i=sidx;i<eidx;i++){ varr_push(&out, vcopy(&b->v.a->v[i])); }
                            free(src); return out;
                        } else { vfree(&sv); vfree(&ev); rt->flow=FL_NONE; rt->err[0]=0; }
                    }
                }
            }
            /* Narrow: _ltng_objh_field(EXPR, "field") where EXPR is a stmt-expr we can eval. */
            if(strncmp(ws(lowered),"_ltng_objh_field(",17)==0){
                const char *ap = ws(lowered) + 17;
                /* find comma separating first arg (possibly nested stmt-expr) from field name */
                int depth=0; const char *comma=NULL;
                for(const char *q=ap; *q; q++){
                    if(*q=='(') depth++;
                    else if(*q==')'){ if(depth==0) { /* end */ break; } depth--; }
                    else if(*q==',' && depth==0){ comma=q; break; }
                }
                if(comma){
                    char arg1[4096]; size_t a1l=(size_t)(comma-ap); if(a1l>=sizeof(arg1)) a1l=sizeof(arg1)-1; memcpy(arg1,ap,a1l); arg1[a1l]=0;
                    const char *fp = ws(comma+1);
                    char fname[256]={0};
                    if(*fp=='"'){ fp++; size_t fi=0; while(fp[fi] && fp[fi]!='"' && fi+1<sizeof(fname)){ fname[fi]=fp[fi]; fi++; } fname[fi]=0; }
                    if(fname[0]){
                        Val objv = eval_expr(rt,e,arg1);
                        if(rt->flow==FL_NONE){
                            if(objv.tag==V_OBJ){ Val *fv=obj_get_ref(&objv,fname); Val outv = fv?vcopy(fv):Vstr(""); vfree(&objv); free(src); return outv; }
                            /* If eval stringified an unboxed obj-field array element, recover the actual element. */
                            if((objv.tag==V_STR) && strstr(arg1,"_ltng_ah_unbox(") && strstr(arg1,"__r=_ltng_v_cstr(__ah->d[__i])") && strstr(arg1,"int __i=(int)(")){
                                const char *unb = strstr(arg1,"_ltng_ah_unbox(");
                                const char *idxp = strstr(arg1,"int __i=(int)(");
                                if(unb && idxp){
                                    unb += strlen("_ltng_ah_unbox(");
                                    char aname[256]={0}; size_t ai=0; while(unb[ai] && unb[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=unb[ai]; ai++; } aname[ai]=0;
                                    Bind *b = aname[0]?env_find(e,aname):NULL;
                                    idxp += strlen("int __i=(int)(");
                                    const char *ep2=idxp; Val iv=eval_expr_p(rt,e,&ep2);
                                    if(rt->flow==FL_NONE && b && b->v.tag==V_ARR && b->v.a){
                                        long long idx=vtoi(&iv); vfree(&iv);
                                        long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
                                        if(idx!=0 && i0>=0 && i0<b->v.a->n){
                                            Val *el=&b->v.a->v[i0];
                                            if(el->tag==V_OBJ){ Val *fv=obj_get_ref(el,fname); Val outv=fv?vcopy(fv):Vstr(""); vfree(&objv); free(src); return outv; }
                                        }
                                    } else { vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0; }
                                }
                            }
                            vfree(&objv);
                        } else { vfree(&objv); rt->flow=FL_NONE; rt->err[0]=0; }
                        /* Recovery when eval_expr couldn't evaluate the stmt-expr at all. */
                        if(strstr(arg1,"_ltng_ah_unbox(") && strstr(arg1,"__r=_ltng_v_cstr(__ah->d[__i])") && strstr(arg1,"int __i=(int)(")){
                            const char *unb = strstr(arg1,"_ltng_ah_unbox(");
                            const char *idxp = strstr(arg1,"int __i=(int)(");
                            if(unb && idxp){
                                unb += strlen("_ltng_ah_unbox(");
                                char aname[256]={0}; size_t ai=0; while(unb[ai] && unb[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=unb[ai]; ai++; } aname[ai]=0;
                                Bind *b = aname[0]?env_find(e,aname):NULL;
                                idxp += strlen("int __i=(int)(");
                                const char *ep2=idxp; Val iv=eval_expr_p(rt,e,&ep2);
                                if(rt->flow==FL_NONE && b && b->v.tag==V_ARR && b->v.a){
                                    long long idx=vtoi(&iv); vfree(&iv);
                                    long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
                                    if(idx!=0 && i0>=0 && i0<b->v.a->n){
                                        Val *el=&b->v.a->v[i0];
                                        if(el->tag==V_OBJ){ Val *fv=obj_get_ref(el,fname); Val outv=fv?vcopy(fv):Vstr(""); free(src); return outv; }
                                    }
                                } else { vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0; }
                            }
                        }
                    }
                }
            }
            /* Narrow: pure read of element from obj-field array (unbox + index). */
            if(lowered[0]=='(' && lowered[1]=='{' && strstr(lowered,"_ltng_ah_unbox(") && strstr(lowered,"__r=_ltng_v_cstr(__ah->d[__i])") && strstr(lowered,"int __i=(int)(") &&
               !strstr(lowered,"_ltng_arr_push") && !strstr(lowered,"_ltng_arr_pop") && !strstr(lowered,"_ltng_arr_set") && !strstr(lowered,"_ltng_arr_insert") && !strstr(lowered,"_ltng_arr_remove") && !strstr(lowered,"_ltng_arr_sort") && !strstr(lowered,"_ltng_arr_reverse") && !strstr(lowered,"_ltng_arr_copy(") && !strstr(lowered,"_ltng_arr_slice(")){
                const char *unb = strstr(lowered,"_ltng_ah_unbox(");
                const char *idxp = strstr(lowered,"int __i=(int)(");
                if(unb && idxp){
                    unb += strlen("_ltng_ah_unbox(");
                    char aname[256]={0}; size_t ai=0; while(unb[ai] && unb[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=unb[ai]; ai++; } aname[ai]=0;
                    Bind *b = aname[0]?env_find(e,aname):NULL;
                    idxp += strlen("int __i=(int)(");
                    const char *ep=idxp; Val iv=eval_expr_p(rt,e,&ep);
                    if(rt->flow==FL_NONE && b && b->v.tag==V_ARR && b->v.a){
                        long long idx=vtoi(&iv); vfree(&iv);
                        long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
                        if(idx!=0 && i0>=0 && i0<b->v.a->n){ Val outv=vcopy(&b->v.a->v[i0]); free(src); return outv; }
                        free(src); return Vnull();
                    }
                    vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0;
                }
            }
            /* Narrow: sort/reverse on temp array literal in stmt-expr returning true. */
            if(lowered[0]=='(' && lowered[1]=='{' && (strstr(lowered,"_ltng_arr_sort(") || strstr(lowered,"_ltng_arr_reverse(")) &&
               !strstr(lowered,"_ltng_arr_push") && !strstr(lowered,"_ltng_arr_pop") && !strstr(lowered,"_ltng_arr_set") && !strstr(lowered,"_ltng_arr_insert") && !strstr(lowered,"_ltng_arr_remove") && !strstr(lowered,"_ltng_arr_copy(") && !strstr(lowered,"_ltng_arr_slice(") && !strstr(lowered,"_ltng_arr_get(") && !strstr(lowered,"_ltng_objh_") && !strstr(lowered,"_ltng_ah_unbox(")){
                const char *fn = strstr(lowered,"_ltng_arr_sort(");
                int is_sort = 1;
                if(!fn){ fn = strstr(lowered,"_ltng_arr_reverse("); is_sort = 0; }
                if(fn){
                    const char *ap = fn + strlen(is_sort?"_ltng_arr_sort(":"_ltng_arr_reverse(");
                    char aname[256]={0}; size_t ai=0;
                    while(ap[ai] && ap[ai]!='-' && ap[ai]!='.' && ap[ai]!=',' && ap[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=ap[ai]; ai++; }
                    aname[ai]=0;
                    /* trim ->d or __ah.d */
                    char base[256]={0};
                    size_t al=strlen(aname);
                    /* aname might be __al_lit8__ah */
                    snprintf(base,sizeof(base),"%s",aname);
                    Bind *b = env_find(e,base);
                    if(!b && al>4 && strcmp(base+al-4,"__ah")==0){ char shortn[256]; memcpy(shortn,base,al-4); shortn[al-4]=0; b=env_find(e,shortn); }
                    if(!b && al>3 && strcmp(base+al-3,"__d")==0){ char shortn[256]; memcpy(shortn,base,al-3); shortn[al-3]=0; b=env_find(e,shortn); }
                    if(b && b->v.tag==V_ARR && b->v.a){
                        if(is_sort){
                            for(int i=0;i<b->v.a->n;i++) for(int j=i+1;j<b->v.a->n;j++){
                                int swap=0;
                                if(b->v.a->v[i].tag==V_STR || b->v.a->v[j].tag==V_STR){ char *sa=vtos(&b->v.a->v[i]); char *sb=vtos(&b->v.a->v[j]); swap=strcmp(sa,sb)>0; free(sa); free(sb); }
                                else swap = vton(&b->v.a->v[i]) > vton(&b->v.a->v[j]);
                                if(swap){ Val t=b->v.a->v[i]; b->v.a->v[i]=b->v.a->v[j]; b->v.a->v[j]=t; }
                            }
                        } else {
                            for(int i=0,j=b->v.a->n-1;i<j;i++,j--){ Val t=b->v.a->v[i]; b->v.a->v[i]=b->v.a->v[j]; b->v.a->v[j]=t; }
                        }
                        free(src); return Vstr("true");
                    }
                }
            }
            /* Narrow: contains/indexof on temp array literal. */
            if(lowered[0]=='(' && lowered[1]=='{' && (strstr(lowered,"_ltng_arr_contains(") || strstr(lowered,"_ltng_arr_indexof(")) &&
               !strstr(lowered,"_ltng_arr_push") && !strstr(lowered,"_ltng_arr_pop") && !strstr(lowered,"_ltng_arr_set") && !strstr(lowered,"_ltng_arr_insert") && !strstr(lowered,"_ltng_arr_remove") && !strstr(lowered,"_ltng_arr_sort") && !strstr(lowered,"_ltng_arr_reverse") && !strstr(lowered,"_ltng_arr_copy(") && !strstr(lowered,"_ltng_arr_slice(") && !strstr(lowered,"_ltng_arr_get(") && !strstr(lowered,"_ltng_objh_") && !strstr(lowered,"_ltng_ah_unbox(")){
                int is_contains = strstr(lowered,"_ltng_arr_contains(") != NULL;
                const char *fn = strstr(lowered, is_contains?"_ltng_arr_contains(":"_ltng_arr_indexof(");
                if(fn){
                    const char *ap = fn + strlen(is_contains?"_ltng_arr_contains(":"_ltng_arr_indexof(");
                    char aname[256]={0}; size_t ai=0;
                    while(ap[ai] && ap[ai]!='-' && ap[ai]!='.' && ap[ai]!=',' && ap[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=ap[ai]; ai++; }
                    aname[ai]=0;
                    size_t al=strlen(aname);
                    Bind *b = env_find(e,aname);
                    if(!b && al>4 && strcmp(aname+al-4,"__ah")==0){ char shortn[256]; memcpy(shortn,aname,al-4); shortn[al-4]=0; b=env_find(e,shortn); }
                    /* extract needle from _ltng_ds_fmt(...) */
                    const char *df = strstr(lowered, "_ltng_ds_fmt(");
                    Val needle = Vnull(); int got_needle=0;
                    if(df && b && b->v.tag==V_ARR && b->v.a){
                        const char *fp = df + strlen("_ltng_ds_fmt(");
                        if(strncmp(fp,"\"%lld\"",6)==0){
                            const char *comma = strchr(fp, ',');
                            if(comma){
                                const char *ep2 = ws(comma+1);
                                /* skip cast like (long long) */
                                if(strncmp(ep2,"(long long)",11)==0) ep2 = ws(ep2+11);
                                needle = eval_expr_p(rt,e,&ep2);
                                if(rt->flow==FL_NONE){ got_needle=1; }
                                else { vfree(&needle); rt->flow=FL_NONE; rt->err[0]=0; }
                            }
                        } else if(strncmp(fp,"\"%g\"",4)==0){
                            const char *comma = strchr(fp, ',');
                            if(comma){
                                const char *ep2 = ws(comma+1);
                                if(strncmp(ep2,"(double)",8)==0) ep2 = ws(ep2+8);
                                needle = eval_expr_p(rt,e,&ep2);
                                if(rt->flow==FL_NONE){ got_needle=1; }
                                else { vfree(&needle); rt->flow=FL_NONE; rt->err[0]=0; }
                            }
                        } else if(strncmp(fp,"\"%s\"",4)==0){
                            const char *comma = strchr(fp, ',');
                            if(comma){
                                const char *ep2 = ws(comma+1);
                                needle = eval_expr_p(rt,e,&ep2);
                                if(rt->flow==FL_NONE){ got_needle=1; }
                                else { vfree(&needle); rt->flow=FL_NONE; rt->err[0]=0; }
                            }
                        }
                    }
                    if(got_needle && b && b->v.tag==V_ARR && b->v.a){
                        char *ns = vtos(&needle);
                        int found = -1;
                        for(int i=0;i<b->v.a->n;i++){
                            char *vs = vtos(&b->v.a->v[i]);
                            int eq = (ns && vs && strcmp(ns,vs)==0);
                            free(vs);
                            if(eq){ found=i; break; }
                        }
                        free(ns); vfree(&needle);
                        if(is_contains){ free(src); return Vstr(found>=0?"true":"false"); }
                        else { char buf[32]; snprintf(buf,sizeof(buf),"%d", found>=0 ? found+1 : -1); free(src); return Vstr(buf); }
                    }
                    if(got_needle) vfree(&needle);
                }
            }
            /* Narrow: pure array join/read stmt-expr: unbox(pack(NAME->d,...)) -> string. */
            if(lowered[0]=='(' && lowered[1]=='{' && strstr(lowered,"_ltng_ah_pack(") && strstr(lowered,"_ltng_ah_unbox(") &&
               !strstr(lowered,"_ltng_arr_push") && !strstr(lowered,"_ltng_arr_pop") && !strstr(lowered,"_ltng_arr_set") && !strstr(lowered,"_ltng_arr_insert") && !strstr(lowered,"_ltng_arr_remove") && !strstr(lowered,"_ltng_arr_sort") && !strstr(lowered,"_ltng_arr_reverse") && !strstr(lowered,"_ltng_arr_copy(") && !strstr(lowered,"_ltng_arr_slice(") && !strstr(lowered,"_ltng_arr_get(") && !strstr(lowered,"_ltng_objh_") && !strstr(lowered,"_ltng_call_")){
                const char *pk = strstr(lowered,"_ltng_ah_pack(");
                if(pk){
                    pk += strlen("_ltng_ah_pack(");
                    char aname[256]={0}; size_t ai=0; while(pk[ai] && pk[ai]!='-' && pk[ai]!='.' && pk[ai]!=',' && pk[ai]!=')' && ai+1<sizeof(aname)){ aname[ai]=pk[ai]; ai++; } aname[ai]=0;
                    size_t al=strlen(aname);
                    Bind *b = aname[0]?env_find(e,aname):NULL;
                    if(!b && al>4 && strcmp(aname+al-4,"__ah")==0){ char shortn[256]; memcpy(shortn,aname,al-4); shortn[al-4]=0; b=env_find(e,shortn); }
                    if(b && b->v.tag==V_ARR && b->v.a){
                        /* join-all pattern */
                        if(strstr(lowered,"_ltng_ds_append(&__r,_ltng_v_cstr(__ah->d[_i]))") && strstr(lowered,"for(int _i=0;_i<__ah->len;_i++)")){
                            char *out=Sdup(""); size_t len=0;
                            for(int i=0;i<b->v.a->n;i++){
                                char *vs=vtos(&b->v.a->v[i]); const char *ss=vs?vs:"";
                                if(i>0){ /* append ", " */ const char *sep=", "; size_t sl=strlen(sep); char *n2=(char*)realloc(out,len+sl+strlen(ss)+1); out=n2; memcpy(out+len,sep,sl); len+=sl; out[len]=0; }
                                size_t sl=strlen(ss); char *n2=(char*)realloc(out,len+sl+1); out=n2; memcpy(out+len,ss,sl); len+=sl; out[len]=0; free(vs);
                            }
                            free(src); return Vstr(out?out:"");
                        }
                        /* single-element read-as-string pattern */
                        if(strstr(lowered,"_ltng_ds_set(&__r,_ltng_v_cstr(__ah->d[__i]))") && strstr(lowered,"int __i=(int)(")){
                            const char *idxp = strstr(lowered,"int __i=(int)(");
                            if(idxp){
                                idxp += strlen("int __i=(int)(");
                                const char *ep=idxp; Val iv=eval_expr_p(rt,e,&ep);
                                if(rt->flow==FL_NONE){
                                    long long idx=vtoi(&iv); vfree(&iv);
                                    long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
                                    if(idx!=0 && i0>=0 && i0<b->v.a->n){ char *sv=vtos(&b->v.a->v[i0]); free(src); return Vstr(sv?sv:""); }
                                    free(src); return Vstr("");
                                }
                                vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0;
                            }
                        }
                    }
                }
            }
            /* Whole-expression lowered stmt-expr handled by the narrow interpreter. */
            if(lowered[0]=='(' && lowered[1]=='{' && (strstr(lowered,"_ltng_arr_") || strstr(lowered,"_ltng_ah_"))){
                const char *endp=stmt_expr_end(lowered);
                if(endp && *ws(endp)==0){
                    size_t bl=(size_t)(endp-lowered-2);
                    char *body=(char*)malloc(bl+1);
                    if(body){
                        memcpy(body,lowered+2,bl); body[bl]=0;
                        Val mv=Vnull();
                        if(eval_stmt_expr_value(rt,e,body,&mv)){
                            free(body); free(src); return mv;
                        }
                        free(body);
                        if(rt->flow==FL_ERR){ free(src); return Vnull(); }
                        rt->flow=FL_NONE; rt->err[0]=0;
                    }
                }
            }
            /* Array-to-string join stmt-expr (lowered write of array value) */
            if(lowered[0]=='(' && lowered[1]=='{' && strstr(lowered,"_ltng_ds_append(&__r,\", \")") && strstr(lowered,"_ltng_arena_push(__r)")){
                const char *endp2=stmt_expr_end(lowered);
                if(endp2){
                    size_t bl2=(size_t)(endp2-lowered-2);
                    char *body2=(char*)malloc(bl2+1);
                    if(body2){ memcpy(body2,lowered+2,bl2); body2[bl2]=0;
                        Val jv=Vnull(); int jr=eval_arr_join_stmt(rt,e,body2,&jv);
                        free(body2);
                        if(jr==1){ free(src); return jv; }
                        if(jr==-1){ free(src); return Vnull(); }
                    }
                }
            }
            /* complex lowered expressions with embedded runtime data-structure ops are unsafe to eval as plain expr,
             * except pure read-only array-get stmt-exprs guarded above/in parse_primary.
             * Also allow pure nested calls that only read via _ltng_objh_field(...) (no stmt-exprs/writes). */
            if((strstr(lowered,"_ltng_arr_") || strstr(lowered,"_ltng_ds_") || strstr(lowered,"_ltng_ah_") || strstr(lowered,"_ltng_obj_")) &&
               !(strstr(lowered,"_ltng_arr_get(") && arr_get_bodies_pure(lowered))){
                int allow_pure_obj_read = 0;
                if(strstr(lowered,"_ltng_objh_field(") && !strstr(lowered,"({") && !strstr(lowered,"_ltng_arr_") && !strstr(lowered,"_ltng_ds_") && !strstr(lowered,"_ltng_ah_")){
                    /* ensure no other _ltng_obj_ helpers besides objh_field */
                    allow_pure_obj_read = 1;
                    const char *scan = lowered;
                    while((scan=strstr(scan,"_ltng_obj"))!=NULL){
                        if(strncmp(scan,"_ltng_objh_field(",17)!=0){ allow_pure_obj_read = 0; break; }
                        scan += 17;
                    }
                }
                if(!allow_pure_obj_read){
                    rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered expr"); free(src); return Vnull();
                }
                /* fall through to generic expr parser */
            }
            /* try generic expr parser (handles some stmt-exprs in parse_primary) */
            {
                const char *p2=lowered;
                Val rv = eval_expr_p(rt,e,&p2);
                p2=ws(p2);
                if(rt->flow==FL_NONE && (*p2==0 || *p2==')')){ if(n->var_type==TYPE_BOOL && (rv.tag==V_INT||rv.tag==V_FLOAT||rv.tag==V_NULL)){ int bv=vtruth(&rv); vfree(&rv); rv=Vbool(bv);} free(src); return rv; }
                if(rt->flow==FL_ERR){ vfree(&rv); free(src); return Vnull(); }
                vfree(&rv);
                rt->flow=FL_NONE; rt->err[0]=0;
            }
            rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered stmt-expr"); free(src); return Vnull();
        }
        /* concat_dyn containing array-join stmt-expr(s) */
        if(strncmp(ws(lowered),"_ltng_concat_dyn(",17)==0 && strstr(lowered,"_ltng_ds_append(&__r,\", \")") && strstr(lowered,"_ltng_arena_push(__r)")){
            const char *cd = ws(lowered) + 17;
            /* skip count arg */
            while(*cd && *cd!=',') cd++;
            if(*cd==',') cd++;
            /* build result by evaluating args (string literals or array-join stmt-exprs) */
            char *res=(char*)malloc(1); size_t rlen=0; if(res) res[0]=0;
            int ok=1;
            while(*cd && ok && res){
                cd=ws(cd);
                if(*cd==')') break;
                if(*cd=='"'){
                    cd++;
                    char tmp[4096]; size_t tn=0;
                    while(*cd && *cd!='"' && tn+1<sizeof(tmp)){
                        if(*cd=='\\' && cd[1]){ cd++; if(*cd=='n') tmp[tn++]='\n'; else if(*cd=='t') tmp[tn++]='\t'; else if(*cd=='r') tmp[tn++]='\r'; else tmp[tn++]=*cd; cd++; }
                        else tmp[tn++]=*cd++;
                    }
                    tmp[tn]=0; if(*cd=='"') cd++;
                    size_t nc2=rlen+tn+1; char *nr2=(char*)realloc(res,nc2); if(!nr2){ ok=0; break; } res=nr2; memcpy(res+rlen,tmp,tn); rlen+=tn; res[rlen]=0;
                } else if(*cd=='(' && cd[1]=='{'){
                    const char *endp2=stmt_expr_end(cd);
                    if(!endp2){ ok=0; break; }
                    size_t bl2=(size_t)(endp2-cd-2);
                    char *body2=(char*)malloc(bl2+1);
                    if(!body2){ ok=0; break; }
                    memcpy(body2,cd+2,bl2); body2[bl2]=0;
                    Val jv=Vnull(); int jr=eval_arr_join_stmt(rt,e,body2,&jv);
                    free(body2);
                    if(jr==1){
                        char *sv=vtos(&jv); size_t sl=sv?strlen(sv):0;
                        size_t nc2=rlen+sl+1; char *nr2=(char*)realloc(res,nc2);
                        if(!nr2){ free(sv); vfree(&jv); ok=0; break; }
                        res=nr2; if(sv){ memcpy(res+rlen,sv,sl); } rlen+=sl; res[rlen]=0; free(sv); vfree(&jv);
                        cd=endp2;
                    } else { vfree(&jv); if(jr==-1){ free(res); free(src); return Vnull(); } ok=0; break; }
                } else {
                    ok=0; break;
                }
                cd=ws(cd);
                if(*cd==','){ cd++; continue; }
                if(*cd==')'){ cd++; break; }
            }
            if(ok && res){
                free(src);
                Val rv=Vstr(res); free(res); return rv;
            }
            free(res);
            rt->flow=FL_NONE; rt->err[0]=0;
        }
        { const char *p=lowered; Val r = eval_expr_p(rt,e,&p); p=ws(p); if(rt->flow==FL_NONE && *p==0){ if(n->var_type==TYPE_BOOL && (r.tag==V_INT||r.tag==V_FLOAT||r.tag==V_NULL)){ int bv=vtruth(&r); vfree(&r); r=Vbool(bv);} free(src); return r; } if(rt->flow==FL_ERR){ vfree(&r); free(src); return Vnull(); } vfree(&r); if(rt->flow!=FL_UNSUP) rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported lowered expr"); free(src); return Vnull(); }
    }
    Val r = eval_expr(rt,e,expr);
    if(n->var_type==TYPE_BOOL && (r.tag==V_INT || r.tag==V_FLOAT || r.tag==V_NULL)) { int b = vtruth(&r); vfree(&r); r = Vbool(b); }
    free(src);
    return r;
}

static Val eval_set_rhs_value(R*rt, Env*e, ASTNode*n){
    if(!n) return Vnull();
    if(n->rhs_src_expr && n->rhs_src_expr[0]){
        const char *tb = n->rhs_src_expr;
        while(*tb && isspace((unsigned char)*tb)) tb++;
        size_t tlen = strlen(tb);
        while(tlen>0 && isspace((unsigned char)tb[tlen-1])) tlen--;
        char tmp[512]; if(tlen >= sizeof(tmp)) tlen = sizeof(tmp)-1;
        memcpy(tmp, tb, tlen); tmp[tlen]=0;
        if(tmp[0]){
            int bare = (isalpha((unsigned char)tmp[0]) || tmp[0]=='_');
            for(size_t i=1; bare && tmp[i]; i++){ if(!(isalnum((unsigned char)tmp[i])||tmp[i]=='_')) bare=0; }
            if(bare){
                Bind *b = env_find(e, tmp);
                if(b) return vcopy(&b->v);
                /* bare ident but not found: fall through to fallback */
            } else {
                const char *ep = tmp;
                Val rv = eval_expr_p(rt,e,&ep);
                ep = ws(ep);
                if(rt->flow==FL_NONE && *ep==0) return rv;
                vfree(&rv);
                if(rt->flow!=FL_ERR){ rt->flow=FL_NONE; rt->err[0]=0; }
            }
        }
    }
    /* fallback */
    /* guard bare-ident fallback when ident is not bound */
    if(n->value){
        const char *v = ws(n->value);
        int bare = (isalpha((unsigned char)v[0]) || v[0]=='_');
        const char *p=v;
        for(; bare && *p; p++){ if(!(isalnum((unsigned char)*p)||*p=='_')) bare=0; }
        if(bare && *p==0 && !env_find(e,v)){
            rt->flow=FL_UNSUP;
            snprintf(rt->err,sizeof(rt->err),"unsupported set RHS ident");
            return Vnull();
        }
    }
    return eval_node(rt,e,n);
}

static void exec_stmt(R*rt, Env*e, ASTNode*n){
    if(!n||rt->flow!=FL_NONE) return;
    if(n->line>0){ rt->cur_line=n->line; rt->cur_col=n->col; }
    switch(n->type){
        case NODE_LET: {
            if(getenv("LTNG_INTERP_DEBUG")) fprintf(stderr,"[let] name=%s value=%s vt=%d is_expr=%d is_var=%d\n", n->name?n->name:"", n->value?n->value:"", (int)n->var_type, n->is_expr, n->is_variable);
            if(n->var_type==TYPE_ARRAY && !n->is_expr){
                /* type-schema arrays [int, string] not supported */
                if(n->value && !strchr(n->value,'"')){
                    int schema_like=1, has_tok=0;
                    const char *pv=n->value;
                    while(*pv){
                        while(*pv==' '||*pv=='\t'||*pv=='|'||*pv==','||*pv=='['||*pv==']') pv++;
                        if(!*pv) break;
                        if(isalpha((unsigned char)*pv) || *pv=='_'){
                            const char *s=pv; while(isalnum((unsigned char)*pv)||*pv=='_') pv++;
                            size_t ln=(size_t)(pv-s);
                            has_tok=1;
                            if(!((ln==3&&strncmp(s,"int",3)==0)||(ln==5&&strncmp(s,"float",5)==0)||(ln==6&&strncmp(s,"string",6)==0)||(ln==4&&strncmp(s,"bool",4)==0)||(ln==3&&strncmp(s,"num",3)==0)||(ln==4&&strncmp(s,"char",4)==0)||(ln==4&&strncmp(s,"null",4)==0))){
                                schema_like=0; break;
                            }
                            continue;
                        }
                        /* digits or other chars => not a pure type schema */
                        schema_like=0; break;
                    }
                    if(schema_like && has_tok){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"array type schema not supported"); return; }
                }
                Val v = Varr();
                /* parse pipe-encoded literal: "1|2|3" */
                const char *p=n->value?n->value:"";
                if(p && *p){
                    char *tmp=Sdup(p);
                    char *save=NULL;
                    char *tok=strtok_r(tmp,"|",&save);
                    int __elem_idx = 0;
                    /* source for disambiguating bare ident tokens: quoted => string literal, unquoted => var ref */
                    char *__arr_src = node_src_expr(rt,n);
                    while(tok){
                        if(v.a){
                            if(v.a->n>=v.a->cap){ int nc=v.a->cap?v.a->cap*2:8; Val*nv=(Val*)realloc(v.a->v,nc*sizeof(Val)); if(nv){v.a->v=nv; v.a->cap=nc;} }
                            if(v.a->n < v.a->cap){
                                /* strip leading marker byte \x01 if present */
                                const char *t=tok; int had_marker=0; while(*t==1){ had_marker=1; t++; }
                                int simple_num=1;
                                const char *q=t; if(*q=='-'||*q=='+') q++; if(!*q) simple_num=0;
                                for(const char *qq=q; *qq; qq++){ if(!(isdigit((unsigned char)*qq)||*qq=='.')) { simple_num=0; break; } }
                                if(strcmp(t,"true")==0) { v.a->v[v.a->n++]=Vbool(1); }
                                else if(strcmp(t,"false")==0) { v.a->v[v.a->n++]=Vbool(0); }
                                else if(simple_num) { if(strchr(t,'.')) v.a->v[v.a->n++]=Vfloat(atof(t)); else v.a->v[v.a->n++]=Vint(atoll(t)); }
                                else {
                                    /* bare identifier tokens in pipe-encoded literals are usually string values, not variable refs */
                                    int bare_ident=(*t=='_'||isalpha((unsigned char)*t));
                                    if(bare_ident){ for(const char *qq=t; *qq; qq++){ if(!(isalnum((unsigned char)*qq)||*qq=='_')){ bare_ident=0; break; } } }
                                    if(bare_ident && strcmp(t,"true")!=0 && strcmp(t,"false")!=0 && strcmp(t,"null")!=0){
                                        /* Disambiguate using original source: quoted element => string literal; unquoted ident => var ref.
                                         * Parser marker byte (\x01) also indicates an identifier/expr element. */
                                        int src_says_ident = had_marker ? 1 : 0;
                                        if(__arr_src){
                                            const char *as = strchr(__arr_src,'[');
                                            if(as){
                                                as++;
                                                int ei=0;
                                                while(*as && ei < __elem_idx){
                                                    while(*as==' '||*as=='\t' || *as=='\n' || *as=='\r') as++;
                                                    if(*as=='"' || *as==39){ char qc=*as++; while(*as && *as!=qc){ if(*as=='\\'&&as[1]) as++; as++; } if(*as==qc) as++; }
                                                    else if(*as=='['){ int d=1; as++; while(*as&&d>0){ if(*as=='[') d++; else if(*as==']') d--; if(d>0) as++; } if(*as==']') as++; }
                                                    else if(*as=='('){ int d=1; as++; while(*as&&d>0){ if(*as=='(') d++; else if(*as==')') d--; if(d>0) as++; } if(*as==')') as++; }
                                                    else { while(*as && *as!=',' && *as!=']') as++; }
                                                    while(*as==' '||*as=='\t' || *as=='\n' || *as=='\r') as++;
                                                    if(*as==','){ as++; ei++; } else break;
                                                }
                                                while(*as==' '||*as=='\t' || *as=='\n' || *as=='\r') as++;
                                                if(ei == __elem_idx){
                                                    if(*as=='"' || *as==39) src_says_ident = 0;
                                                    else if(*as=='_'||isalpha((unsigned char)*as)){
                                                        const char *is2=as; while(isalnum((unsigned char)*is2)||*is2=='_') is2++;
                                                        size_t iln=(size_t)(is2-as);
                                                        if(iln==strlen(t) && strncmp(as,t,iln)==0) src_says_ident = 1;
                                                    }
                                                }
                                            }
                                        }
                                        if(src_says_ident){
                                            const char *ep=t; Val ev=eval_expr_p(rt,e,&ep); ep=ws(ep);
                                            Bind *vb = env_find(e,t);
                                            if((vb || had_marker) && rt->flow==FL_NONE && *ep==0){ v.a->v[v.a->n++]=ev; }
                                            else { vfree(&ev); rt->flow=FL_NONE; rt->err[0]=0; v.a->v[v.a->n++]=Vstr(t); }
                                        } else {
                                            v.a->v[v.a->n++]=Vstr(t);
                                        }
                                    } else {
                                        const char *ep=t; Val ev=eval_expr_p(rt,e,&ep);
                                        ep=ws(ep);
                                        if(rt->flow==FL_NONE && *ep==0){ v.a->v[v.a->n++]=ev; }
                                        else if(rt->flow==FL_ERR){ vfree(&ev); vfree(&v); free(tmp); if(__arr_src) free(__arr_src); return; }
                                        else { vfree(&ev); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported array literal element"); vfree(&v); free(tmp); if(__arr_src) free(__arr_src); return; }
                                    }
                                }
                            }
                        }
                        tok=strtok_r(NULL,"|",&save);
                        __elem_idx++;
                    }
                    free(tmp);
                    if(__arr_src) free(__arr_src);
                }
                if(v.tag==V_ARR && v.a && n->array_dim_count>1 && n->array_dims){
                    v.a->ndim = n->array_dim_count;
                    for(int _di=0; _di<n->array_dim_count && _di<8; _di++) v.a->dims[_di]=n->array_dims[_di];
                }
                env_def(e, n->name, v, 0, 0);
                break;
            }
            if(n->var_type==TYPE_OBJECT && !n->is_expr){
                Val _ov = schema_object_val(rt,e,n->name);
                env_def(e, n->name, _ov, 0, 0);
                if(n->name) bind_obj_fields_flat(e, n->name, &_ov, 0);
                break;
            }
            /* typed declaration like: let a = int (default value, locked) */
            if(n->is_type_decl){
                Val v = eval_node(rt,e,n);
                if(rt->flow==FL_UNSUP||rt->flow==FL_ERR) { vfree(&v); return; }
                if(n->var_type==TYPE_STRING && v.tag!=V_STR){ char*s=vtos(&v); vfree(&v); v=Vstr(s); free(s); }
                else if(n->var_type==TYPE_INT && v.tag!=V_INT){ long long iv=vtoi(&v); vfree(&v); v=Vint(iv); }
                else if(n->var_type==TYPE_FLOAT && v.tag!=V_FLOAT){ double dv=vton(&v); vfree(&v); v=Vfloat(dv); }
                else if(n->var_type==TYPE_NUM && v.tag!=V_INT && v.tag!=V_FLOAT){ double dv=vton(&v); vfree(&v); if(dv==(long long)dv) v=Vint((long long)dv); else v=Vfloat(dv); }
                else if(n->var_type==TYPE_BOOL && v.tag!=V_BOOL){ int bv=vtruth(&v); vfree(&v); v=Vbool(bv); }
                env_def(e, n->name, v, 0, 1);
                break;
            }
            Val v = eval_node(rt,e,n);
            if(rt->flow==FL_UNSUP||rt->flow==FL_ERR) { vfree(&v); return; }
            /* type coercion by declared type */
            if(n->var_type==TYPE_STRING && v.tag!=V_STR){
                /* Preserve numeric results from cstr-wrapped indirect calls (lowering artifact;
                 * native stores as char* but _ltng_v_from_cstr preserves numeric semantics). */
                int keep_num = 0;
                if((v.tag==V_INT||v.tag==V_FLOAT||v.tag==V_NUM) && n->value && strncmp(n->value,"_ltng_v_cstr(__ltng_call_indirect(",34)==0) keep_num=1;
                /* Preserve object/array identity through lowered cstr temps (objh handles/array writeback). */
                int keep_obj = (v.tag==V_OBJ || v.tag==V_ARR);
                if(!keep_num && !keep_obj){ char*s=vtos(&v); vfree(&v); v=Vstr(s); free(s); }
            }
            else if(n->var_type==TYPE_INT && v.tag!=V_INT){ long long iv=vtoi(&v); vfree(&v); v=Vint(iv); }
            else if(n->var_type==TYPE_FLOAT && v.tag!=V_FLOAT){ double dv=vton(&v); vfree(&v); v=Vfloat(dv); }
            else if(n->var_type==TYPE_NUM && n->is_expr){ double dv=vton(&v); vfree(&v); Val nv; memset(&nv,0,sizeof(nv)); nv.tag=V_NUM; nv.numf=1; nv.f=dv; nv.s=Sdup(""); v=nv; }
            else if(n->var_type==TYPE_BOOL && v.tag!=V_BOOL){ int bv=vtruth(&v); vfree(&v); v=Vbool(bv); }
            /* Recovery: object-typed let got stringified "[object]"/"object" from a lowered call. */
            if(n->var_type==TYPE_OBJECT && v.tag==V_STR && n->value && strstr(n->value,"_ltng_v_null()")){
                const char *_vs = v.s ? v.s : "";
                if(strcmp(_vs,"object")==0 || strcmp(_vs,"[object]")==0){
                    Val _rv = try_eval_lowered_call(rt,e,n->value);
                    if(rt->flow==FL_NONE && _rv.tag==V_OBJ){ vfree(&v); v=_rv; }
                    else { vfree(&_rv); rt->flow=FL_NONE; rt->err[0]=0; }
                }
            }
            env_def(e, n->name, v, 0, 0);
            if(v.tag==V_OBJ && n->name) bind_obj_fields_flat(e, n->name, &v, 0);
            break;
        }
        case NODE_CONST: {
            Val v = eval_node(rt,e,n);
            if(rt->flow==FL_UNSUP||rt->flow==FL_ERR) { vfree(&v); return; }
            env_def(e, n->name, v, 1, 1);
            break;
        }
        case NODE_SET: {
            /* Object computed bracket property set: set o[k] = expr */
            if (n->obj_key_expr && n->obj_key_expr[0]) {
                Val v = eval_set_rhs_value(rt,e,n);
                if(rt->flow==FL_UNSUP||rt->flow==FL_ERR) { vfree(&v); return; }
                /* evaluate key */
                char *ks = NULL;
                int got_ks = 0;
                if(n->obj_key_src_expr && n->obj_key_src_expr[0]){
                    const char *tb=n->obj_key_src_expr; while(*tb && isspace((unsigned char)*tb)) tb++;
                    size_t tlen=strlen(tb); while(tlen>0 && isspace((unsigned char)tb[tlen-1])) tlen--;
                    char tmp[512]; if(tlen>=sizeof(tmp)) tlen=sizeof(tmp)-1; memcpy(tmp,tb,tlen); tmp[tlen]=0;
                    if(tmp[0]){
                        int bare=(isalpha((unsigned char)tmp[0])||tmp[0]=='_');
                        for(size_t i=1; bare && tmp[i]; i++){ if(!(isalnum((unsigned char)tmp[i])||tmp[i]=='_')) bare=0; }
                        if(bare){
                            Bind *kb=env_find(e,tmp);
                            if(kb){ ks=vtos(&kb->v); if(!ks) ks=Sdup(""); got_ks=1; }
                        } else {
                            const char *ep=tmp;
                            Val kv=eval_expr_p(rt,e,&ep); ep=ws(ep);
                            if(rt->flow==FL_NONE && *ep==0){ ks=vtos(&kv); if(!ks) ks=Sdup(""); vfree(&kv); got_ks=1; }
                            else { vfree(&kv); if(rt->flow!=FL_ERR){ rt->flow=FL_NONE; rt->err[0]=0; } }
                        }
                    }
                }
                if(!got_ks){
                    /* fallback: evaluate obj_key_expr (strip const char* cast) */
                    const char *ke = n->obj_key_expr;
                    if(strncmp(ws(ke),"(const char*)",13)==0) ke = ws(ws(ke)+13);
                    /* bare ident guard */
                    const char *tb=ws(ke); int bare=0;
                    if(isalpha((unsigned char)tb[0])||tb[0]=='_'){ bare=1; const char *pp=tb; while(*pp && (isalnum((unsigned char)*pp)||*pp=='_')) pp++; if(*ws(pp)!=0) bare=0; }
                    if(bare){ char bid[256]; size_t bl=0; while(tb[bl] && (isalnum((unsigned char)tb[bl])||tb[bl]=='_') && bl+1<sizeof(bid)){ bid[bl]=tb[bl]; bl++; } bid[bl]=0;
                        Bind *kb=env_find(e,bid); if(!kb){ free(ks); vfree(&v); if(rt->flow!=FL_ERR){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported computed bracket set key"); } return; }
                        ks=vtos(&kb->v); if(!ks) ks=Sdup(""); got_ks=1;
                    } else {
                        Val kv = eval_expr(rt,e,ke);
                        if(rt->flow==FL_NONE){ ks=vtos(&kv); if(!ks) ks=Sdup(""); vfree(&kv); got_ks=1; }
                        else { vfree(&kv); free(ks); vfree(&v); if(rt->flow!=FL_ERR){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported computed bracket set key"); } return; }
                    }
                }
                ObjSchema *sc = n->obj_key_ambig_param ? NULL : obj_lookup(n->name);
                int did = 0;
                Bind *bb = env_find(e, n->name);
                if (sc) {
                    int in_sc = 0;
                    for (int i=0;i<sc->count;i++) if(strcmp(sc->fields[i].name, ks?ks:"")==0) { in_sc = 1; break; }
                    if (in_sc) {
                        char *fv = obj_resolve_field_alloc(n->name, ks?ks:"");
                        env_set(e, fv, vcopy(&v));
                        free(fv);
                        if (bb && bb->v.tag == V_OBJ) obj_set(&bb->v, ks?ks:"", vcopy(&v));
                    }
                    did = 1; /* schema-known flattened storage ignores non-schema keys natively */
                } else if (bb && bb->v.tag == V_OBJ) {
                    obj_set(&bb->v, ks?ks:"", vcopy(&v)); did = 1;
                } else if (bb && bb->v.tag == V_ARR) {
                    /* Ambiguous: array-param indexed by key may actually be numeric array index. */
                    long long nidx = bb->v.a ? bb->v.a->n : 0;
                    long long idx = 0;
                    if(interp_obj_key_index(ks?ks:"", nidx, &idx) && bb->v.a && idx>=0 && idx<nidx){
                        vfree(&bb->v.a->v[idx]); bb->v.a->v[idx]=vcopy(&v);
                    }
                    /* non-numeric/0/OOB: silent no-op (parity with native) */
                    did = 1;
                }
                free(ks); vfree(&v);
                if(!did) {
                    rt->flow=FL_UNSUP;
                    snprintf(rt->err, sizeof(rt->err), "unsupported computed bracket set base");
                }
                break;
            }
            /* No-schema object bracket property set: set o["key"] = expr */
            if (n->array_index && n->array_index[0]) {
                Val v = eval_set_rhs_value(rt,e,n);
                if(rt->flow==FL_UNSUP||rt->flow==FL_ERR) { vfree(&v); return; }
                Bind *bb = env_find(e, n->name);
                if (bb && bb->v.tag == V_OBJ) {
                    obj_set(&bb->v, n->array_index, v);
                } else {
                    /* unsupported object handle form: avoid wrong output */
                    vfree(&v);
                    rt->flow = FL_UNSUP;
                    snprintf(rt->err, sizeof(rt->err), "unsupported object bracket set on non-V_OBJ");
                }
                break;
            }
            /* Object-literal assignment is lowered to a placeholder value by
             * codegen; materialize it from the parser schema so flattened
             * field reads (name__field) resolve in the interpreter. */
            Val v = (n->var_type==TYPE_OBJECT && !n->is_expr && obj_lookup(n->name)) ? schema_object_val(rt,e,n->name) : eval_node(rt,e,n);
            if(rt->flow==FL_UNSUP||rt->flow==FL_ERR) { vfree(&v); return; }
            if(n->var_type==TYPE_OBJECT && v.tag==V_STR && n->value && strstr(n->value,"_ltng_v_null()")){
                const char *_vs = v.s ? v.s : "";
                if(strcmp(_vs,"object")==0 || strcmp(_vs,"[object]")==0){
                    Val _rv = try_eval_lowered_call(rt,e,n->value);
                    if(rt->flow==FL_NONE && _rv.tag==V_OBJ){ vfree(&v); v=_rv; }
                    else { vfree(&_rv); rt->flow=FL_NONE; rt->err[0]=0; }
                }
            }
            env_set(e, n->name, v);
            if(v.tag==V_OBJ && n->name) bind_obj_fields_flat(e, n->name, &v, 0);
            break;
        }
        case NODE_WRITE: {
            Val v = eval_node(rt,e,n);
            if(rt->flow==FL_UNSUP||rt->flow==FL_ERR){ vfree(&v); return; }
            char *s = vtos(&v);
            if(n->write_no_nl){ fputs(s, stdout); if(n->write_space) fputc(' ', stdout); }
            else { fputs(s, stdout); fputc('\n', stdout); }
            fflush(stdout);
            free(s); vfree(&v);
            break;
        }
        case NODE_WARN: {
            Val v = eval_node(rt,e,n); char*s=vtos(&v);
            fprintf(stderr, "Warning: %s\n", s?s:""); free(s); vfree(&v); break;
        }
        case NODE_READ: {
            fflush(stdout);
            char buf[4096];
            if(fgets(buf, sizeof(buf), stdin)){
                size_t l=strlen(buf); while(l>0 && (buf[l-1]=='\n'||buf[l-1]=='\r')) buf[--l]=0;
                env_set(e, n->name, Vstr(buf));
            } else {
                env_set(e, n->name, Vstr(""));
            }
            break;
        }
        case NODE_THROW: {
            /* name holds type (quoted), value holds message expr */
            const char *typeexpr = n->name?n->name:"";
            char *sv = node_src_expr(rt,n);
            const char *msgexpr = sv?sv:(n->value?n->value:"");
            int bare = ((!n->name || !n->name[0]) && (!msgexpr || !msgexpr[0]));
            if(bare){
                /* rethrow current */
                free(sv);
                if(!rt->err_type[0]) snprintf(rt->err_type,sizeof(rt->err_type),"Error");
                if(!rt->err_msg[0]) snprintf(rt->err_msg,sizeof(rt->err_msg),"%s", rt->err[0]?rt->err:"error");
                snprintf(rt->err,sizeof(rt->err),"%s", rt->err_msg);
                rt->flow=FL_ERR;
                break;
            }
            /* exc rethrow / object-literal throw lowered by parser: name/value are var refs */
            if(n->is_exc_rethrow && n->for_var && n->for_var[0]){
                Bind *tb = env_find(e, typeexpr);
                Bind *mb = env_find(e, msgexpr);
                ObjSchema *osch = (!tb || !mb) ? obj_lookup(n->for_var) : NULL;
                char *ts = NULL; char *ms = NULL;
                if(tb) ts = vtos(&tb->v);
                if(mb) ms = vtos(&mb->v);
                if((!ts || !ms) && osch){
                    for(int oi=0; oi<osch->count; oi++){
                        if(!ts && strcmp(osch->fields[oi].name,"type")==0 && osch->fields[oi].value){
                            const char *v=osch->fields[oi].value;
                            if(v[0]=='"'){ size_t vl=strlen(v); if(vl>=2 && v[vl-1]=='"'){ ts=(char*)malloc(vl-1); if(ts){ memcpy(ts,v+1,vl-2); ts[vl-2]=0; } } }
                            if(!ts) ts=Sdup(v);
                        }
                        if(!ms && strcmp(osch->fields[oi].name,"message")==0 && osch->fields[oi].value){
                            const char *v=osch->fields[oi].value;
                            if(v[0]=='"'){ size_t vl=strlen(v); if(vl>=2 && v[vl-1]=='"'){ ms=(char*)malloc(vl-1); if(ms){ memcpy(ms,v+1,vl-2); ms[vl-2]=0; } } }
                            if(!ms) ms=Sdup(v);
                        }
                    }
                }
                if(!ts || !ms){ free(ts); free(ms); free(sv); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported throw ident"); break; }
                snprintf(rt->err_type, sizeof(rt->err_type), "%s", ts?ts:"Error");
                snprintf(rt->err_msg, sizeof(rt->err_msg), "%s", ms?ms:"error");
                snprintf(rt->err, sizeof(rt->err), "%s", ms?ms:"error");
                snprintf(rt->err_func, sizeof(rt->err_func), "%s", rt->cur_func?rt->cur_func:"");
                const char *base = n->for_var;
                char *ln=_ltng_cfmt("%s__line", base);
                char *vn=_ltng_cfmt("%s__value", base);
                char *fn=_ltng_cfmt("%s__function", base);
                char *trn=_ltng_cfmt("%s__trace", base);
                char *sn=_ltng_cfmt("%s__stack", base);
                Bind *lb=ln?env_find(e,ln):NULL; Bind *vb=vn?env_find(e,vn):NULL;
                Bind *fb=fn?env_find(e,fn):NULL; Bind *trb=trn?env_find(e,trn):NULL; Bind *sb=sn?env_find(e,sn):NULL;
                if(fb && fb->v.tag==V_STR && fb->v.s) snprintf(rt->err_func,sizeof(rt->err_func),"%s",fb->v.s);
                if(trb && trb->v.tag==V_STR && trb->v.s) snprintf(rt->err_trace,sizeof(rt->err_trace),"%s",trb->v.s);
                else if(sb && sb->v.tag==V_STR && sb->v.s) snprintf(rt->err_trace,sizeof(rt->err_trace),"%s",sb->v.s);
                else build_trace(rt, n->line, n->col);
                vfree(&rt->err_obj); rt->err_obj = Vobj();
                obj_set(&rt->err_obj, "type", Vstr(ts?ts:"Error"));
                obj_set(&rt->err_obj, "message", Vstr(ms?ms:"error"));
                obj_set(&rt->err_obj, "value", vb?vcopy(&vb->v):Vstr(ms?ms:"error"));
                obj_set(&rt->err_obj, "line", lb?vcopy(&lb->v):Vint(0));
                obj_set(&rt->err_obj, "function", Vstr(rt->err_func));
                obj_set(&rt->err_obj, "trace", Vstr(rt->err_trace));
                obj_set(&rt->err_obj, "stack", Vstr(rt->err_trace));
                if(osch){
                    for(int oi=0; oi<osch->count; oi++){
                        const char *fnm=osch->fields[oi].name; const char *v=osch->fields[oi].value;
                        if(!fnm||!v) continue;
                        if(strcmp(fnm,"type")==0||strcmp(fnm,"message")==0||strcmp(fnm,"value")==0||strcmp(fnm,"line")==0||strcmp(fnm,"function")==0||strcmp(fnm,"trace")==0||strcmp(fnm,"stack")==0) continue;
                        if(obj_get_ref(&rt->err_obj, fnm)) continue;
                        if(v[0]=='"'){ size_t vl=strlen(v); if(vl>=2&&v[vl-1]=='"'){ char *sv2=(char*)malloc(vl-1); if(sv2){ memcpy(sv2,v+1,vl-2); sv2[vl-2]=0; obj_set(&rt->err_obj, fnm, Vstr(sv2)); free(sv2); continue; } } }
                        obj_set(&rt->err_obj, fnm, Vstr(v));
                    }
                }
                { const char *extras[] = {"code","detail","name","status","level","id","cause",NULL};
                  for(int ei=0; extras[ei]; ei++){
                      char *kn=_ltng_cfmt("%s__%s", base, extras[ei]); Bind *kb=kn?env_find(e,kn):NULL;
                      if(kb && !obj_get_ref(&rt->err_obj, extras[ei])) obj_set(&rt->err_obj, extras[ei], vcopy(&kb->v));
                      if(kn) free(kn);
                  }
                }
                free(ln); free(vn); free(fn); free(trn); free(sn);
                free(ts); free(ms); free(sv);
                rt->flow = FL_ERR;
                break;
            }
            if(msgexpr && (strstr(msgexpr,"_ltng_") || msgexpr[0]=='{' || strstr(msgexpr,"type =") || strstr(msgexpr,"type="))) { free(sv); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported throw expr"); break; }
            /* throwing a caught exception object / complex value not supported natively */
            if(msgexpr && msgexpr[0] && msgexpr[0]!='"' && msgexpr[0]!='\'' && !(msgexpr[0]>='0'&&msgexpr[0]<='9') && msgexpr[0]!='-'){
                /* allow simple string literal only; identifiers/object-ish throws fallback */
                const char *p=msgexpr; int simple_ident=1; while(*p){ if(!(isalnum((unsigned char)*p)||*p=='_')){ simple_ident=0; break; } p++; }
                if(simple_ident){ free(sv); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported throw ident"); break; }
            }
            if(!typeexpr || !typeexpr[0]) typeexpr="\"Error\"";
            Val tv = eval_expr(rt,e,typeexpr);
            Val mv = eval_expr(rt,e,msgexpr);
            char *ts = vtos(&tv); char *ms = vtos(&mv); vfree(&tv); vfree(&mv);
            snprintf(rt->err_type, sizeof(rt->err_type), "%s", ts?ts:"Error");
            snprintf(rt->err_msg, sizeof(rt->err_msg), "%s", ms?ms:"error");
            snprintf(rt->err, sizeof(rt->err), "%s", ms?ms:"error");
            snprintf(rt->err_func, sizeof(rt->err_func), "%s", rt->cur_func?rt->cur_func:"");
            build_trace(rt, n->line, n->col);
            vfree(&rt->err_obj); rt->err_obj = Vobj();
            obj_set(&rt->err_obj, "type", Vstr(ts?ts:"Error"));
            obj_set(&rt->err_obj, "message", Vstr(ms?ms:"error"));
            obj_set(&rt->err_obj, "value", Vstr(ms?ms:"error"));
            obj_set(&rt->err_obj, "line", Vint(n->line));
            obj_set(&rt->err_obj, "function", Vstr(rt->err_func));
            obj_set(&rt->err_obj, "trace", Vstr(rt->err_trace));
            obj_set(&rt->err_obj, "stack", Vstr(rt->err_trace));
            free(ts); free(ms); free(sv);
            rt->flow = FL_ERR;
            break;
        }
        case NODE_TRY: {
            rt->try_depth++;
            Env *tin = env_new(e);
            exec_list(rt,tin,n->body);
            env_free(tin);
            rt->try_depth--;
            if(rt->flow==FL_ERR){
                char *msg = Sdup(rt->err_msg[0]?rt->err_msg:rt->err);
                char *typ = Sdup(rt->err_type[0]?rt->err_type:"Error");
                int handled = 0;
                for(ASTNode *cp=n->params; cp && !handled; cp=cp->next){
                    const char *ct = cp->catch_type ? cp->catch_type : "";
                    if(ct[0]){
                        int matched = 0;
                        const char *p0 = ct;
                        while(*p0 && !matched){
                            const char *bar = strchr(p0, '|');
                            size_t tl = bar ? (size_t)(bar-p0) : strlen(p0);
                            char tbuf[128]; if(tl>=sizeof(tbuf)) tl=sizeof(tbuf)-1;
                            memcpy(tbuf,p0,tl); tbuf[tl]=0;
                            if(tbuf[0] && exc_is_subtype(typ, tbuf)) matched = 1;
                            if(!bar) break;
                            p0 = bar+1;
                        }
                        if(!matched) continue;
                    }
                    /* catch matches */
                    rt->flow=FL_NONE; rt->err[0]=0;
                    /* keep active caught exception for bare rethrow */
                    snprintf(rt->err_type,sizeof(rt->err_type),"%s", typ?typ:"Error");
                    snprintf(rt->err_msg,sizeof(rt->err_msg),"%s", msg?msg:"error");
                    Env *cin = env_new(e);
                    const char *cname = (cp->name && cp->name[0])?cp->name:((cp->for_var&&cp->for_var[0])?cp->for_var:"e");
                    Val eobj = (rt->err_obj.tag==V_OBJ) ? vcopy(&rt->err_obj) : Vobj();
                    if(eobj.tag!=V_OBJ){ vfree(&eobj); eobj=Vobj(); }
                    if(!obj_get_ref(&eobj,"type")) obj_set(&eobj,"type", Vstr(typ?typ:"Error"));
                    if(!obj_get_ref(&eobj,"message")) obj_set(&eobj,"message", Vstr(msg?msg:"error"));
                    if(!obj_get_ref(&eobj,"value")) obj_set(&eobj,"value", Vstr(msg?msg:"error"));
                    if(!obj_get_ref(&eobj,"function")) obj_set(&eobj,"function", Vstr(rt->err_func));
                    if(!obj_get_ref(&eobj,"trace")) obj_set(&eobj,"trace", Vstr(rt->err_trace));
                    if(!obj_get_ref(&eobj,"stack")) obj_set(&eobj,"stack", Vstr(rt->err_trace));
                    env_def(cin, cname, vcopy(&eobj), 0, 0);
                    char *mname = _ltng_cfmt("%s__message", cname);
                    char *tname = _ltng_cfmt("%s__type", cname);
                    char *vname = _ltng_cfmt("%s__value", cname);
                    char *fname = _ltng_cfmt("%s__function", cname);
                    char *trname = _ltng_cfmt("%s__trace", cname);
                    char *sname = _ltng_cfmt("%s__stack", cname);
                    if(mname){ env_def(cin, mname, Vstr(msg), 0, 0); free(mname); }
                    if(tname){ env_def(cin, tname, Vstr(typ), 0, 0); free(tname); }
                    if(vname){ env_def(cin, vname, Vstr(msg), 0, 0); free(vname); }
                    if(fname){ env_def(cin, fname, Vstr(rt->err_func), 0, 0); free(fname); }
                    if(trname){ env_def(cin, trname, Vstr(rt->err_trace), 0, 0); free(trname); }
                    if(sname){ env_def(cin, sname, Vstr(rt->err_trace), 0, 0); free(sname); }
                    if(eobj.tag==V_OBJ && eobj.o){
                        for(int ei=0; ei<eobj.o->n; ei++){
                            if(!eobj.o->k[ei]) continue;
                            char *kn=_ltng_cfmt("%s__%s", cname, eobj.o->k[ei]);
                            if(kn){ env_def(cin, kn, vcopy(&eobj.o->v[ei]), 0, 0); free(kn); }
                        }
                    }
                    if(cp->for_var && cp->for_var[0]){
                        env_def(cin, cp->for_var, vcopy(&eobj), 0, 0);
                        char *m2=_ltng_cfmt("%s__message", cp->for_var); if(m2){ env_def(cin,m2,Vstr(msg),0,0); free(m2);}
                        char *t2=_ltng_cfmt("%s__type", cp->for_var); if(t2){ env_def(cin,t2,Vstr(typ),0,0); free(t2);}
                        char *v2=_ltng_cfmt("%s__value", cp->for_var); if(v2){ env_def(cin,v2,Vstr(msg),0,0); free(v2);}
                        char *f2=_ltng_cfmt("%s__function", cp->for_var); if(f2){ env_def(cin,f2,Vstr(rt->err_func),0,0); free(f2);}
                        char *tr2=_ltng_cfmt("%s__trace", cp->for_var); if(tr2){ env_def(cin,tr2,Vstr(rt->err_trace),0,0); free(tr2);}
                        char *s2=_ltng_cfmt("%s__stack", cp->for_var); if(s2){ env_def(cin,s2,Vstr(rt->err_trace),0,0); free(s2);}
                        if(eobj.tag==V_OBJ && eobj.o){
                            for(int ei=0; ei<eobj.o->n; ei++){
                                if(!eobj.o->k[ei]) continue;
                                char *kn=_ltng_cfmt("%s__%s", cp->for_var, eobj.o->k[ei]);
                                if(kn){ env_def(cin, kn, vcopy(&eobj.o->v[ei]), 0, 0); free(kn); }
                            }
                        }
                    }
                    vfree(&eobj);
                    if(cp->body) exec_list(rt,cin,cp->body);
                    env_free(cin);
                    handled = 1;
                    break;
                }
                if(!handled){
                    /* no catch matched: keep error propagating (finally will still run) */
                }
                free(msg); free(typ);
            } else if(rt->flow==FL_NONE){
                if(n->has_else && n->else_body){ Env *ein=env_new(e); exec_list(rt,ein,n->else_body); env_free(ein); }
            }
            /* finally */
            if(n->has_finally && n->cases && rt->flow!=FL_UNSUP){
                Flow saved=rt->flow; int sx=rt->exit_code; char se[256]; char setp[128]; char sem[256]; memcpy(se,rt->err,sizeof(se)); memcpy(setp,rt->err_type,sizeof(setp)); memcpy(sem,rt->err_msg,sizeof(sem));
                rt->flow=FL_NONE;
                Env *fin=env_new(e); exec_list(rt,fin,n->cases); env_free(fin);
                if(rt->flow==FL_NONE){ rt->flow=saved; rt->exit_code=sx; memcpy(rt->err,se,sizeof(se)); memcpy(rt->err_type,setp,sizeof(setp)); memcpy(rt->err_msg,sem,sizeof(sem)); }
            }
            break;
        }
        case NODE_IF: {
            char *cond = node_best_expr(rt,n,n->value?n->value:"0"); const char *condp = cond?cond:"0";
            if(getenv("LTNG_INTERP_DEBUG")) fprintf(stderr,"[if] condp=%s node.value=%s is_expr=%d vt=%d\n", condp?condp:"", n->value?n->value:"", n->is_expr, (int)n->var_type);
            Val c = eval_expr(rt,e,condp); int tv=vtruth(&c); if(getenv("LTNG_INTERP_DEBUG")) fprintf(stderr,"[if] tv=%d tag=%d\n", tv, (int)c.tag); vfree(&c); free(cond);
            if(tv){ Env*in=env_new(e); exec_list(rt,in,n->body); env_free(in); }
            else {
                ASTNode *el=n->orelse; int done=0;
                while(el && !done && rt->flow==FL_NONE){
                    if(el->type==NODE_IF){ char *ec2=node_best_expr(rt,el,el->value?el->value:"0"); const char *ecp=ec2?ec2:"0"; Val c2=eval_expr(rt,e,ecp); int t2=vtruth(&c2); vfree(&c2); free(ec2);
                        if(t2){ Env*in=env_new(e); exec_list(rt,in,el->body); env_free(in); done=1; } else el=el->orelse; }
                    else { Env*in=env_new(e); exec_list(rt,in,el->body?el->body:el->orelse); env_free(in); done=1; }
                }
                if(!done && rt->flow==FL_NONE && n->else_body){ Env*in=env_new(e); exec_list(rt,in,n->else_body); env_free(in); }
            }
            break;
        }
        case NODE_WHILE: {
            while(rt->flow==FL_NONE){ char *cond=node_best_expr(rt,n,n->value?n->value:"0"); const char *condp=cond?cond:"0"; Val c=eval_expr(rt,e,condp); int tv=vtruth(&c); vfree(&c); free(cond); if(!tv) break; Env*in=env_new(e); exec_list(rt,in,n->body); env_free(in); if(rt->flow==FL_BREAK){rt->flow=FL_NONE; break;} if(rt->flow==FL_CONT){rt->flow=FL_NONE; continue;} }
            break;
        }
        case NODE_DO_WHILE: {
            do { Env*in=env_new(e); exec_list(rt,in,n->body); env_free(in); if(rt->flow==FL_BREAK){rt->flow=FL_NONE; break;} if(rt->flow==FL_CONT){rt->flow=FL_NONE;} if(rt->flow!=FL_NONE) break; char *cond=node_best_expr(rt,n,n->value?n->value:"0"); Val c=eval_expr(rt,e,cond?cond:"0"); int tv=vtruth(&c); vfree(&c); free(cond); if(!tv) break; } while(rt->flow==FL_NONE);
            break;
        }
        case NODE_SWITCH: {
            char *disc_src=node_best_expr(rt,n,n->value?n->value:""); const char *disc_expr=disc_src?disc_src:"";
            /* if lowered contains _ltng_ we can't safely eval */
            if(disc_expr && strstr(disc_expr,"_ltng_")){ free(disc_src); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported switch expr"); break; }
            Val disc = eval_expr(rt,e,disc_expr);
            free(disc_src);
            int matched=0;
            for(ASTNode *c=n->cases; c && rt->flow==FL_NONE; c=c->next){
                if(c->is_default){
                    Env *in=env_new(e); exec_list(rt,in,c->body); env_free(in);
                    matched=1; break;
                } else {
                    char *cvsrc=node_best_expr(rt,c,c->value?c->value:""); const char *cvexpr=cvsrc?cvsrc:"";
                    if(cvexpr && strstr(cvexpr,"_ltng_")){ vfree(&disc); free(cvsrc); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported case expr"); break; }
                    Val cv = eval_expr(rt,e,cvexpr); free(cvsrc);
                    int eq=0;
                    if(disc.tag==V_STR || cv.tag==V_STR){ char *a=vtos(&disc), *b=vtos(&cv); eq=(strcmp(a,b)==0); free(a); free(b); }
                    else { eq = (vton(&disc) == vton(&cv)); }
                    vfree(&cv);
                    if(eq){ Env *in=env_new(e); exec_list(rt,in,c->body); env_free(in); matched=1; break; }
                }
            }
            vfree(&disc);
            (void)matched;
            break;
        }
        case NODE_FOR: {
            if(n->for_var && n->for_start && n->for_step_op=='E'){
                /* for (x in arr) - only simple ident source */
                if(strchr(n->for_start,'.') || strchr(n->for_start,'(') || strchr(n->for_start,' ')) { rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"complex for-in"); break; }
                Bind *ab=env_find(e,n->for_start);
                if(strncmp(n->for_start,"__fi_",5)==0 && !(ab && ab->v.tag==V_ARR && ab->v.a)){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"for-in temp source"); break; }
                if(!ab || ab->v.tag!=V_ARR || !ab->v.a){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"for-in on non-array"); break; }
                for(int i=0;i<ab->v.a->n && rt->flow==FL_NONE;i++){
                    env_def(e,n->for_var, vcopy(&ab->v.a->v[i]), 0, 0);
                    Env*in=env_new(e); exec_list(rt,in,n->body); env_free(in);
                    if(rt->flow==FL_BREAK){ rt->flow=FL_NONE; break; }
                    if(rt->flow==FL_CONT){ rt->flow=FL_NONE; continue; }
                }
                break;
            }
            if(n->for_var && n->for_start && n->for_end){
                Val sv=eval_expr(rt,e,n->for_start); Val ev=eval_expr(rt,e,n->for_end); long long cur=vtoi(&sv), endv=vtoi(&ev); long long step=1;
                if(n->for_step && n->for_step[0]){ Val st=eval_expr(rt,e,n->for_step); step=vtoi(&st); vfree(&st);} 
                if(step==0) step=1;
                vfree(&sv); vfree(&ev);
                env_def(e,n->for_var,Vint(cur),0,0);
                while(rt->flow==FL_NONE){ Bind*b=env_find(e,n->for_var); long long cv=b?vtoi(&b->v):cur; if(step>0?cv>endv:cv<endv) break; Env*in=env_new(e); exec_list(rt,in,n->body); env_free(in); if(rt->flow==FL_BREAK){rt->flow=FL_NONE; break;} if(rt->flow==FL_CONT){rt->flow=FL_NONE;} if(rt->flow!=FL_NONE) break; b=env_find(e,n->for_var); if(b){ long long nv=vtoi(&b->v)+step; vfree(&b->v); b->v=Vint(nv);} cur+=step; }
            } else { rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported for form"); }
            break;
        }
        case NODE_RETURN: { Val rv = eval_node(rt,e,n); if(rt->flow!=FL_NONE && rt->flow!=FL_RET){ vfree(&rv); break; } rt->ret = rv; rt->flow=FL_RET; break; }
        case NODE_EXIT: { Val v=eval_node(rt,e,n); if(rt->flow!=FL_NONE && rt->flow!=FL_EXIT){ vfree(&v); break; } rt->exit_code=(int)vtoi(&v); vfree(&v); rt->flow=FL_EXIT; break; }
        case NODE_BREAK: rt->flow=FL_BREAK; break;
        case NODE_CONTINUE: rt->flow=FL_CONT; break;
        case NODE_BLOCK: { Env*in=env_new(e); exec_list(rt,in,n->body); env_free(in); break; }
        case NODE_CALL: {
            if(n->is_base_assign && n->args && n->args->value && n->args->value[0]){
                const char *recv=n->args->value;
                Bind *rb=env_find(e,recv);
                if(!rb){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"base-assign recv not found"); break; }
                if(n->args->var_type == TYPE_ARRAY || rb->v.tag==V_ARR){
                    Val v=call_func_node(rt,e,n);
                    if(rt->flow!=FL_NONE){ vfree(&v); break; }
                    if(v.tag==V_STR) varr_ensure_pipe(&v);
                    if(v.tag==V_ARR && v.a){
                        if(rb->v.tag==V_ARR && rb->v.a){
                            if(v.a != rb->v.a){
                                for(int i=0;i<rb->v.a->n;i++) vfree(&rb->v.a->v[i]);
                                rb->v.a->n=0;
                                for(int i=0;i<v.a->n;i++) varr_push(&rb->v, vcopy(&v.a->v[i]));
                            }
                            vfree(&v);
                        } else {
                            vfree(&rb->v);
                            rb->v = v;
                        }
                    } else if((v.tag==V_NULL || (v.tag==V_STR && (!v.s || !v.s[0]))) && rb->v.tag==V_ARR && rb->v.a){
                        /* no explicit return / void -> keep receiver */
                        vfree(&v);
                    } else {
                        vfree(&v); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"base-assign array result"); break;
                    }
                    break;
                } else {
                    Val v=call_func_node(rt,e,n);
                    if(rt->flow!=FL_NONE){ vfree(&v); break; }
                    vfree(&rb->v);
                    rb->v = v;
                    break;
                }
            }
            Val v=call_func_node(rt,e,n); vfree(&v); break;
        }
        case NODE_UNSET: { if(n->name) env_unset(e,n->name); break; }
        case NODE_ARRAY_PUSH: {
            Bind *b=env_find(e,n->name);
            if(b && b->v.tag==V_STR) varr_ensure_pipe(&b->v);
            if(!b || b->v.tag!=V_ARR || !b->v.a){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"push on non-array"); break; }
            Val v = eval_expr(rt,e, n->value ? n->value : "0"); if(rt->flow!=FL_NONE){ vfree(&v); break; }
            if(b->v.a->n>=b->v.a->cap){ int nc=b->v.a->cap?b->v.a->cap*2:8; Val*nv=(Val*)realloc(b->v.a->v,nc*sizeof(Val)); if(!nv){vfree(&v); rt->flow=FL_ERR; break;} b->v.a->v=nv; b->v.a->cap=nc; }
            b->v.a->v[b->v.a->n++]=v; break;
        }
        case NODE_ARRAY_POP: {
            Bind *b=env_find(e,n->name);
            if(b && b->v.tag==V_STR) varr_ensure_pipe(&b->v);
            if(!b || b->v.tag!=V_ARR || !b->v.a){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"pop on non-array"); break; }
            if(n->value && n->value[0]){ /* pop(index) */ long long idx=atoll(n->value); if(idx==0){ rt->flow=FL_UNSUP; break; } long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx; if(i0>=0 && i0<b->v.a->n){ vfree(&b->v.a->v[i0]); memmove(&b->v.a->v[i0], &b->v.a->v[i0+1], (size_t)(b->v.a->n-i0-1)*sizeof(Val)); b->v.a->n--; } }
            else { if(b->v.a->n>0){ b->v.a->n--; vfree(&b->v.a->v[b->v.a->n]); } }
            break;
        }
        case NODE_ARRAY_SET: {
            Bind *b=env_find(e,n->name);
            if(b && b->v.tag==V_STR) varr_ensure_pipe(&b->v);
            if(!b || b->v.tag!=V_ARR || !b->v.a){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"set on non-array"); break; }
            Val v = eval_expr(rt,e, n->value ? n->value : "0"); if(rt->flow!=FL_NONE){ vfree(&v); break; }
            long long idx=0;
            if(n->array_index && n->array_index[0]){
                /* Lowered assignment indices use __i0 for the source index and
                 * return the normalized 0-based __idx. Recover the source index
                 * here; ordinary source indices still use the normal parser. */
                if(strstr(n->array_index,"__i0 = (int)(") && !strstr(n->array_index,"_ltng_arr_get(")){
                    int ir=eval_i0_from_body(rt,e,n->array_index,&idx);
                    if(ir<0){ vfree(&v); break; }
                    if(!ir){
                        /* Flattened multi-dimensional _ltng_arr_setv uses a
                         * combined __idx; recover the 0-based flat index. */
                        if(strstr(n->array_index,"__i1") && strstr(n->array_index,"__idx")){
                            long long flat=0;
                            int fr=eval_multidim_flat_index(rt,e,n->array_index,&flat);
                            if(fr<0){ vfree(&v); break; }
                            if(!fr){ vfree(&v); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported array assignment index"); break; }
                            if(flat<0){ vfree(&v); break; } /* native _ltng_arr_setv: ignore OOB */
                            idx=flat+1;
                        } else {
                            vfree(&v); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported array assignment index"); break;
                        }
                    }
                } else {
                    const char *p=n->array_index; Val iv=eval_expr_p(rt,e,&p); if(rt->flow!=FL_NONE){ vfree(&iv); vfree(&v); break; } idx=vtoi(&iv); vfree(&iv);
                }
            }
            if(idx==0){ vfree(&v); rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"array index 0"); break; }
            /* Lowered setters ignore out-of-range writes; don't emulate them by
             * growing the array. */
            if(n->array_index && strstr(n->array_index,"__i0 = (int)(")){
                long long n0=b->v.a->n;
                long long i0=idx>0?idx-1:n0+idx;
                if(i0<0 || i0>=n0){ vfree(&v); break; }
            }
            long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
            if(i0<0){ vfree(&v); break; }
            while(i0>=b->v.a->n){ if(b->v.a->n>=b->v.a->cap){ int nc=b->v.a->cap?b->v.a->cap*2:8; Val*nv=(Val*)realloc(b->v.a->v,nc*sizeof(Val)); if(!nv){vfree(&v); rt->flow=FL_ERR; break;} b->v.a->v=nv; b->v.a->cap=nc; } b->v.a->v[b->v.a->n++]=Vnull(); }
            if(rt->flow!=FL_NONE){ vfree(&v); break; }
            coerce_arr_elem_store(&b->v, &v);
            vfree(&b->v.a->v[i0]); b->v.a->v[i0]=v; break;
        }
        case NODE_ARRAY_FIELD_SET: {
            Bind *b=env_find(e,n->name);
            if(b && b->v.tag==V_STR) varr_ensure_pipe(&b->v);
            if(!b || b->v.tag!=V_ARR || !b->v.a){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"field-set on non-array"); break; }
            long long idx=0;
            if(n->array_index && n->array_index[0]){
                const char *aip=n->array_index;
                /* Lowered 1-based index computation stmt-expr used for field-sets:
                 * ({ int __i0 = (int)(IDX); ... int __idx = __i0; __idx; }) */
                const char *ip = strstr(aip,"int __i0 = (int)(");
                if(ip && strstr(aip,"int __idx = __i0")){
                    ip += strlen("int __i0 = (int)(");
                    int d=1; const char *q=ip;
                    while(*q && d>0){ if(*q=='(') d++; else if(*q==')') d--; if(d>0) q++; }
                    char ibuf[256]; size_t il=(size_t)(q-ip);
                    if(il>=sizeof(ibuf)) il=sizeof(ibuf)-1;
                    memcpy(ibuf,ip,il); ibuf[il]=0;
                    const char *ep=ibuf; Val iv=eval_expr_p(rt,e,&ep);
                    if(rt->flow==FL_NONE && *ws(ep)==0){ idx=vtoi(&iv); vfree(&iv); }
                    else { vfree(&iv); rt->flow=FL_NONE; rt->err[0]=0; idx=0; }
                } else {
                    const char *p=aip; Val iv=eval_expr_p(rt,e,&p); if(rt->flow!=FL_NONE){ vfree(&iv); break; } idx=vtoi(&iv); vfree(&iv);
                }
            }
            long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
            if(idx==0 || i0<0 || i0>=b->v.a->n){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"field-set bad index"); break; }
            if(b->v.a->v[i0].tag!=V_OBJ){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"field-set on non-object element"); break; }
            const char *field = n->value ? n->value : "";
            Val vv = n->for_start ? eval_expr(rt,e,n->for_start) : Vnull();
            if(rt->flow!=FL_NONE){ vfree(&vv); break; }
            obj_set(&b->v.a->v[i0], field, vv);
            break;
        }
        case NODE_ARRAY_INSERT: {
            Bind *b=env_find(e,n->name);
            if(b && b->v.tag==V_STR) varr_ensure_pipe(&b->v);
            if(!b || b->v.tag!=V_ARR || !b->v.a){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"insert on non-array"); break; }
            const char *p=n->value?n->value:"0"; Val iv=eval_expr_p(rt,e,&p); if(rt->flow!=FL_NONE){ vfree(&iv); break; } long long idx=vtoi(&iv); vfree(&iv);
            /* element is in array_index field per codegen */
            const char *p2=n->array_index?n->array_index:""; Val ev2=eval_expr(rt,e,p2); if(rt->flow!=FL_NONE){ vfree(&ev2); break; }
            if(idx==0){ idx=1; }
            long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx; if(i0<0) i0=0; if(i0>b->v.a->n) i0=b->v.a->n;
            if(b->v.a->n>=b->v.a->cap){ int nc=b->v.a->cap?b->v.a->cap*2:8; Val*nv=(Val*)realloc(b->v.a->v,nc*sizeof(Val)); if(!nv){vfree(&ev2); rt->flow=FL_ERR; break;} b->v.a->v=nv; b->v.a->cap=nc; }
            memmove(&b->v.a->v[i0+1], &b->v.a->v[i0], (size_t)(b->v.a->n-i0)*sizeof(Val));
            b->v.a->v[i0]=ev2; b->v.a->n++; break;
        }
        case NODE_ARRAY_REMOVE: {
            Bind *b=env_find(e,n->name);
            if(b && b->v.tag==V_STR) varr_ensure_pipe(&b->v);
            if(!b || b->v.tag!=V_ARR || !b->v.a){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"remove on non-array"); break; }
            const char *p=n->value?n->value:"0"; Val iv=eval_expr_p(rt,e,&p); if(rt->flow!=FL_NONE){ vfree(&iv); break; } long long idx=vtoi(&iv); vfree(&iv);
            if(idx==0) break;
            long long i0 = idx>0?idx-1:(long long)b->v.a->n+idx;
            if(i0>=0 && i0<b->v.a->n){ vfree(&b->v.a->v[i0]); memmove(&b->v.a->v[i0], &b->v.a->v[i0+1], (size_t)(b->v.a->n-i0-1)*sizeof(Val)); b->v.a->n--; }
            break;
        }
        case NODE_ARRAY_REVERSE: {
            Bind *b=env_find(e,n->name);
            if(!b || b->v.tag!=V_ARR || !b->v.a){ rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"non-array op"); break; }
            for(int i=0,j=b->v.a->n-1;i<j;i++,j--){ Val t=b->v.a->v[i]; b->v.a->v[i]=b->v.a->v[j]; b->v.a->v[j]=t; }
            break;
        }
        case NODE_ARRAY_SORT: {
            Bind *b=env_find(e,n->name);
            if(!b || b->v.tag!=V_ARR || !b->v.a){ rt->flow=FL_UNSUP; break; }
            /* simple numeric/string sort */
            for(int i=0;i<b->v.a->n;i++) for(int j=i+1;j<b->v.a->n;j++){
                int swap=0;
                if(b->v.a->v[i].tag==V_STR || b->v.a->v[j].tag==V_STR){ char *a=vtos(&b->v.a->v[i]); char *bb=vtos(&b->v.a->v[j]); swap=strcmp(a,bb)>0; free(a); free(bb); }
                else swap = vton(&b->v.a->v[i]) > vton(&b->v.a->v[j]);
                if(swap){ Val t=b->v.a->v[i]; b->v.a->v[i]=b->v.a->v[j]; b->v.a->v[j]=t; }
            }
            break;
        }
        case NODE_ARRAY_COPY: {
            /* copy src (n->value holds src cname/name) into dest (n->name) */
            Bind *src=env_find(e,n->value);
            if(!src) src=env_find(e,n->name); /* fallback */
            if(n->is_alias){
                /* Alias/share: destination names the same array object. */
                if(!src){ rt->flow=FL_UNSUP; break; }
                if(src->v.tag==V_STR) varr_ensure_pipe(&src->v);
                if(src->v.tag!=V_ARR || !src->v.a){ rt->flow=FL_UNSUP; break; }
                env_def(e,n->name,vcopy(&src->v),0,0);
                break;
            }
            Val tmp_arr; memset(&tmp_arr,0,sizeof(tmp_arr)); int tmp_arr_used=0;
            const Val *srcv = src ? &src->v : NULL;
            if(srcv && srcv->tag==V_STR){
                tmp_arr = vcopy(srcv);
                varr_ensure_pipe(&tmp_arr);
                if(tmp_arr.tag==V_ARR) { srcv=&tmp_arr; tmp_arr_used=1; }
            }
            if(!srcv || srcv->tag!=V_ARR || !srcv->a){ if(tmp_arr_used) vfree(&tmp_arr); rt->flow=FL_UNSUP; break; }
            Val dst=Varr();
            for(int i=0;i<srcv->a->n;i++){
                if(dst.a->n>=dst.a->cap){ int nc=dst.a->cap?dst.a->cap*2:8; Val*nv=(Val*)realloc(dst.a->v,nc*sizeof(Val)); if(!nv) break; dst.a->v=nv; dst.a->cap=nc; }
                dst.a->v[dst.a->n++]=vcopy(&srcv->a->v[i]);
            }
            if(tmp_arr_used) vfree(&tmp_arr);
            env_def(e,n->name,dst,0,0);
            break;
        }
        case NODE_ARRAY_SLICE: {
            Bind *src=env_find(e,n->value);
            if(!src || src->v.tag!=V_ARR || !src->v.a){ rt->flow=FL_UNSUP; break; }
            /* array_index holds "start,end" */
            long long sidx=1,eidx=(long long)src->v.a->n;
            if(n->array_index && n->array_index[0]){
                const char *p=n->array_index; Val sv=eval_expr_p(rt,e,&p); sidx=vtoi(&sv); vfree(&sv);
                p=ws(p); if(*p==','){ p++; Val ev2=eval_expr_p(rt,e,&p); eidx=vtoi(&ev2); vfree(&ev2); }
            }
            if(sidx==0 || eidx==0){ rt->flow=FL_ERR; snprintf(rt->err,sizeof(rt->err),"slice index 0 invalid"); break; }
            long long sl=(long long)src->v.a->n;
            if(sidx>0) sidx=sidx-1; else if(sidx<0) sidx=sl+sidx;
            if(eidx>0) eidx=eidx-1; else if(eidx<0) eidx=sl+eidx;
            if(sidx<0) sidx=0;
            if(eidx<0) eidx=0;
            if(eidx>sl) eidx=sl;
            if(sidx>sl) sidx=sl;
            if(sidx>eidx) sidx=eidx;
            long long cnt=eidx-sidx;
            Val dst=Varr();
            for(long long i=0;i<cnt;i++){
                long long j=sidx+i;
                if(j<0 || j>=sl) continue;
                if(dst.a->n>=dst.a->cap){ int nc=dst.a->cap?dst.a->cap*2:8; Val*nv=(Val*)realloc(dst.a->v,nc*sizeof(Val)); if(!nv) break; dst.a->v=nv; dst.a->cap=nc; }
                dst.a->v[dst.a->n++]=vcopy(&src->v.a->v[j]);
            }
            env_def(e,n->name,dst,0,0);
            break;
        }
        default:
            rt->flow=FL_UNSUP; snprintf(rt->err,sizeof(rt->err),"unsupported node type %d",(int)n->type); break;
    }
}
static void exec_list(R*rt, Env*e, ASTNode*n){ for(ASTNode*c=n;c && rt->flow==FL_NONE;c=c->next) exec_stmt(rt,e,c); }

int ltng_interp_run(Program *program, ErrorState *errors, const char *source, const char *source_path) {
    (void)errors;
    cap_boxes_reset();
    R rt; memset(&rt,0,sizeof(rt)); rt.prog=program; rt.src=source; rt.path=source_path; rt.flow=FL_NONE; rt.ret=Vnull();
    Env *global = env_new(NULL);
    trace_push(&rt, "main", 1, 1);
    exec_list(&rt, global, program ? program->head : NULL);
    int rc = 0;
    if(rt.flow==FL_EXIT) rc = rt.exit_code;
    else if(rt.flow==FL_RET) rc = 0;
    else if(rt.flow==FL_UNSUP) { if(getenv("LTNG_INTERP_DEBUG")) fprintf(stderr,"[interp-unsup] %s (%s)\n", rt.err[0]?rt.err:"unsupported", source_path?source_path:""); rc = 127; }
    else if(rt.flow==FL_ERR) {
        const char *typ = rt.err_type[0]?rt.err_type:"Error";
        const char *msg = rt.err_msg[0]?rt.err_msg:(rt.err[0]?rt.err:"");
        if(msg[0]) fprintf(stderr, "%s: %s\n", typ, msg);
        else fprintf(stderr, "%s\n", typ);
        if(rt.err_trace[0]) fputs(rt.err_trace, stderr);
        rc = 1;
    }
    else rc = rt.exit_code;
    env_free(global);
    vfree(&rt.ret);
    vfree(&rt.err_obj);
    return rc;
}
