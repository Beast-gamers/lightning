#include "parser_internal.h"

/* When a numeric operator (- * / %) encounters a dynamic string-backed operand
   (e.g. unknown-elem array access), we coerce the left side with atof() and set
   this flag so the next unknown-elem array read also emits atof(). One-shot. */
static int g_force_next_dyn_numeric = 0;

#define SNPRINTF_FULL(buf,cap,...) do{ char *_sf=_ltng_cfmt(__VA_ARGS__); if(_sf){ free(buf); buf=_sf; (cap)=(int)strlen(_sf)+1; } else { (cap)=(buf)?(int)strlen(buf)+1:0; } }while(0)
#define EXPR_APPEND(buf,cap,pos,...) do{ int _sa_n; for(;;){ _sa_n=snprintf((buf)+(pos),(cap)-(pos),__VA_ARGS__); if(_sa_n<0){(buf)[pos]=0;break;} if(_sa_n>=(cap)-(pos)){int _sa_nc=(cap)*2; if(_sa_nc<(pos)+_sa_n+1)_sa_nc=(pos)+_sa_n+1; char*_sa_nb=(char*)realloc((buf),_sa_nc); if(!_sa_nb)break; (buf)=_sa_nb; (cap)=_sa_nc; continue;} (pos)+=_sa_n; break;} }while(0)

#define BUF_SET(bufp,cap,...) do{ char *_sf=_ltng_cfmt(__VA_ARGS__); if(_sf){ free(*(bufp)); *(bufp)=_sf; *(cap)=(int)strlen(_sf)+1; } }while(0)
static void _expr_ensure(char **p, int *cap, int need) {
    if (*cap > need) return;
    int nc = *cap * 2;
    if (nc <= need) nc = need + 1;
    char *nb = (char*)realloc(*p, nc);
    if (!nb) return;
    *p = nb; *cap = nc;
}


static char *obj_key_c_escape(const char *s) {
    size_t cap = (s ? strlen(s) : 0) * 2 + 8;
    char *out = (char*)malloc(cap);
    if (!out) return NULL;
    size_t j = 0;
    for (const char *p = s ? s : ""; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') { out[j++] = '\\'; out[j++] = (char)c; }
        else if (c == '\n') { out[j++] = '\\'; out[j++] = 'n'; }
        else if (c == '\r') { out[j++] = '\\'; out[j++] = 'r'; }
        else if (c == '\t') { out[j++] = '\\'; out[j++] = 't'; }
        else { out[j++] = (char)c; }
    }
    out[j] = 0;
    return out;
}

static char *ltng_trim_ws_dup(const char *s) {
    if (!s) return NULL;
    const char *b = s;
    while (*b && isspace((unsigned char)*b)) b++;
    const char *e = b + strlen(b);
    while (e > b && isspace((unsigned char)e[-1])) e--;
    size_t n = (size_t)(e - b);
    char *out = (char*)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, b, n);
    out[n] = 0;
    return out;
}

static char *ltng_unwrap_num_ident(const char *expr) {
    /* returns malloc'd bare IDENT if expr is atof(IDENT) or atoll(IDENT), else NULL */
    if (!expr) return NULL;
    const char *p = expr;
    int is_atof = (strncmp(p, "atof(", 5) == 0);
    int is_atoll = (strncmp(p, "atoll(", 6) == 0);
    if (!is_atof && !is_atoll) return NULL;
    p += is_atof ? 5 : 6;
    const char *id0 = p;
    if (!(*p && (isalpha((unsigned char)*p) || *p == '_'))) return NULL;
    while (*p && (isalnum((unsigned char)*p) || *p == '_')) p++;
    const char *id1 = p;
    if (*p != ')') return NULL;
    p++;
    if (*p != '\0') return NULL;
    size_t n = (size_t)(id1 - id0);
    char *out = (char*)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, id0, n);
    out[n] = 0;
    return out;
}

static char *ltng_kstr_expr(const char *kexpr, VarType kvt2) {
    if (!kexpr) kexpr = "\"\"";
    char *uid = ltng_unwrap_num_ident(kexpr);
    if (uid) {
        char *out = _ltng_cfmt("(const char*)(%s)", uid);
        free(uid);
        return out ? out : ltng_strdup("(const char*)(\"\")");
    }
    if (kvt2 == TYPE_STRING || kvt2 == TYPE_CHAR || kvt2 == TYPE_NULL) {
        char *out = _ltng_cfmt("(const char*)(%s)", kexpr);
        return out ? out : ltng_strdup("(const char*)(\"\")");
    }
    if (kvt2 == TYPE_INT) {
        char *out = _ltng_cfmt("_ltng_arena_dsfmt(\"%%lld\",(long long)(%s))", kexpr);
        return out ? out : ltng_strdup("\"\"");
    }
    {
        char *out = _ltng_cfmt("_ltng_arena_dsfmt(\"%%g\",(double)(%s))", kexpr);
        return out ? out : ltng_strdup("\"\"");
    }
}

static char *ltng_kstr_for_ident_cname(const char *cname) {
    char *out = _ltng_cfmt("(const char*)(%s)", cname ? cname : "\"\"");
    return out ? out : ltng_strdup("(const char*)(\"\")");
}


const char *ltng_interp_end(const char *p) {
    int depth = 0;
    int in_str = 0;
    char q = 0;
    for (const char *s = p; *s; s++) {
        char c = *s;
        if (in_str) {
            if (c == '\\' && s[1]) { s++; continue; }
            if (c == q) in_str = 0;
            continue;
        }
        if (c == '"' || c == '\'') { in_str = 1; q = c; continue; }
        if (c == '(' || c == '[' || c == '{') { depth++; continue; }
        if (c == ')' || c == ']' || c == '}') {
            if (depth == 0 && c == ')' && s[1] == '}') return s;
            if (depth > 0) depth--;
            continue;
        }
    }
    return NULL;
}
char *ltng_build_interp_expr(const char *str, SymbolTable *table) {
    int has = 0;
    for (const char *p = str; *p; p++) { if (p[0]=='\\' && p[1]=='{' && p[2]=='(') { p += 2; continue; } if (p[0]=='{' && p[1]=='(') { has = 1; break; } }
    if (!has) return NULL;
    int fmtc=256, fmtl=0; char *fmt=(char*)malloc(fmtc); if(!fmt) return NULL; fmt[0]=0;
    int argc2=256, argl=0; char *args=(char*)malloc(argc2); if(!args){ free(fmt); return NULL; } args[0]=0;
    #define _BIE_FE(n) do{ int _need=fmtl+(n)+4; if(_need>fmtc){ int _nc=fmtc*2; while(_nc<_need)_nc*=2; char*_nb=(char*)realloc(fmt,_nc); if(!_nb) goto _bie_err; fmt=_nb; fmtc=_nc; } }while(0)
    #define _BIE_AE(n) do{ int _need=argl+(n)+4; if(_need>argc2){ int _nc=argc2*2; while(_nc<_need)_nc*=2; char*_nb=(char*)realloc(args,_nc); if(!_nb) goto _bie_err; args=_nb; argc2=_nc; } }while(0)
    #define _BIE_AADD(...) do{ for(;;){ int _av=argc2-argl; int _sn=snprintf(args+argl,_av>0?_av:0,__VA_ARGS__); if(_sn<0) goto _bie_err; if(_sn>=_av){ _BIE_AE(_sn+1); continue; } argl+=_sn; break; } }while(0)
    for (const char *sp = str; *sp; ) {
        if (*sp == '\\' && sp[1] == '{' && sp[2] == '(') {
            _BIE_FE(2); fmt[fmtl++]='{'; fmt[fmtl++]='('; fmt[fmtl]=0; sp+=3;
        } else if (*sp == '{' && sp[1] == '(') {
            const char *vstart = sp + 2;
            const char *end = ltng_interp_end(vstart);
            if (end) {
                int vlen = (int)(end - vstart);
                char *vname = (char*)malloc((size_t)vlen + 1);
                if (!vname) goto _bie_err;
                memcpy(vname, vstart, (size_t)vlen); vname[vlen]=0;
                {
                    int esz=256; char *eo=(char*)malloc(esz); if(eo) eo[0]=0;
                    VarType et = eo ? parse_expression_from_string(vname, table, &eo, &esz) : TYPE_INT;
                    if (et == TYPE_FLOAT || et == TYPE_NUM) { _BIE_FE(2); fmt[fmtl++]='%'; fmt[fmtl++]='g'; fmt[fmtl]=0; _BIE_AADD(", (double)(%s)", eo?eo:"0"); }
                    else if (et == TYPE_BOOL) { _BIE_FE(2); fmt[fmtl++]='%'; fmt[fmtl++]='s'; fmt[fmtl]=0; _BIE_AADD(", ((%s)?\"true\":\"false\")", eo?eo:"0"); }
                    else if (et == TYPE_STRING || et == TYPE_CHAR || et == TYPE_OBJECT) { _BIE_FE(2); fmt[fmtl++]='%'; fmt[fmtl++]='s'; fmt[fmtl]=0; _BIE_AADD(", (%s)", eo?eo:"\"\""); }
                    else { _BIE_FE(4); fmt[fmtl++]='%'; fmt[fmtl++]='l'; fmt[fmtl++]='l'; fmt[fmtl++]='d'; fmt[fmtl]=0; _BIE_AADD(", (long long)(%s)", eo?eo:"0"); }
                    free(eo);
                }
                free(vname);
                sp = end + 2;
            } else { _BIE_FE(2); fmt[fmtl++]='{'; fmt[fmtl++]='('; fmt[fmtl]=0; sp+=2; }
        } else if (*sp == '%') { _BIE_FE(2); fmt[fmtl++]='%'; fmt[fmtl++]='%'; fmt[fmtl]=0; sp++; }
        else if (*sp == '\\') { _BIE_FE(2); fmt[fmtl++]='\\'; fmt[fmtl++]='\\'; fmt[fmtl]=0; sp++; }
        else if (*sp == '"') { _BIE_FE(2); fmt[fmtl++]='\\'; fmt[fmtl++]='"'; fmt[fmtl]=0; sp++; }
        else if (*sp == '\n') { _BIE_FE(2); fmt[fmtl++]='\\'; fmt[fmtl++]='n'; fmt[fmtl]=0; sp++; }
        else if (*sp == '\t') { _BIE_FE(2); fmt[fmtl++]='\\'; fmt[fmtl++]='t'; fmt[fmtl]=0; sp++; }
        else { _BIE_FE(1); fmt[fmtl++]=*sp; fmt[fmtl]=0; sp++; }
    }
    {
        size_t nlen = strlen("({ char *__is=_ltng_ds_new(\"\"); _ltng_ds_setfmt(&__is, \"\"%s); _ltng_arena_push(__is); })") + strlen(fmt) + strlen(args) + 16;
        char *out = (char*)malloc(nlen);
        if (!out) goto _bie_err;
        snprintf(out, nlen, "({ char *__is=_ltng_ds_new(\"\"); _ltng_ds_setfmt(&__is, \"%s\"%s); _ltng_arena_push(__is); })", fmt, args);
        free(fmt); free(args);
        #undef _BIE_FE
        #undef _BIE_AE
        #undef _BIE_AADD
        return out;
    }
_bie_err:
    free(fmt); free(args);
    #undef _BIE_FE
    #undef _BIE_AE
    #undef _BIE_AADD
    return NULL;
}
int parse_array_literal(Lexer *lexer, SymbolTable *table, ASTNode *node) {
    /* The caller has already consumed the opening '['. Parse the remaining
       elements/nested arrays until the matching ']'. Arrays are stored as a
       flat, row-major list of values. Arrays may have any number of dimensions.
       Element encoding in node->value (pipe-separated): a leading '\x01' marks
       a variable/C-expression element (its C name follows); otherwise the text
       is pushed as a string literal value. */
    int depth = 1;                 /* nesting level, outer '[' already consumed */
    int max_depth = 1;             /* deepest nesting level seen */
    int elem_count = 0;
    int vcap = 4096;
    char *values = (char*)calloc(1, (size_t)vcap);
    int vpos = 0;
    if (!values) return -1;

    /* Dynamically sized counters, grown as needed for arbitrary depth. */
    int cap_depth = 16;
    int *elem_counts = calloc(cap_depth, sizeof(int));
    int *max_elem_counts = calloc(cap_depth, sizeof(int));
    int *child_counts = calloc(cap_depth, sizeof(int));
    int *max_child_counts = calloc(cap_depth, sizeof(int));
    VarType elem_type = TYPE_NULL; /* inferred homogeneous element type (TYPE_NULL=unknown/mixed) */
    int elem_type_set = 0;
    int schema_allowed_types = 0; /* bitmask for type-schema array literal like [int, string] */
    int schema_elem_count = 0;
    int value_elem_count = 0;

    while (lexer->current < lexer->count) {
        Token t = lexer_peek(lexer);

        if (t.type == TOKEN_NEWLINE || t.type == TOKEN_EOF) break;

        if (t.type == TOKEN_LBRACKET) {
            lexer_next(lexer);
            /* Starting a child group of the current group. */
            if (depth >= cap_depth) {
                int new_cap = cap_depth * 2;
                elem_counts = realloc(elem_counts, new_cap * sizeof(int));
                max_elem_counts = realloc(max_elem_counts, new_cap * sizeof(int));
                child_counts = realloc(child_counts, new_cap * sizeof(int));
                max_child_counts = realloc(max_child_counts, new_cap * sizeof(int));
                for (int d = cap_depth; d < new_cap; d++) {
                    elem_counts[d] = 0;
                    max_elem_counts[d] = 0;
                    child_counts[d] = 0;
                    max_child_counts[d] = 0;
                }
                cap_depth = new_cap;
            }
            child_counts[depth]++;
            if (child_counts[depth] > max_child_counts[depth]) {
                max_child_counts[depth] = child_counts[depth];
            }
            depth++;
            if (depth > max_depth) max_depth = depth;
            elem_counts[depth] = 0;
            child_counts[depth] = 0;
            continue;
        }

        if (t.type == TOKEN_RBRACKET) {
            lexer_next(lexer);
            if (depth == 1) {
                depth = 0;
                break; /* matching outer ']' */
            }
            if (elem_counts[depth] > max_elem_counts[depth]) {
                max_elem_counts[depth] = elem_counts[depth];
            }
            depth--;
            continue;
        }

        if (t.type == TOKEN_COMMA) {
            lexer_next(lexer);
            continue;
        }

        /* Element value: scalar expression or simple literal/identifier. */
        Token t1 = lexer_peek(lexer);
        Token t2 = (lexer->current + 1 < lexer->count) ? lexer->tokens[lexer->current + 1] : t1;
        if (t1.type == TOKEN_LBRACE) {
            static int _obj_lit_arr_ctr = 0;
            char *_tmpn = _ltng_cfmt("__arr_obj_%d", ++_obj_lit_arr_ctr);
            if (!_tmpn) continue;
            char *_tmpm = mangle_name_alloc(_tmpn);
            free(_tmpn);
            lexer_next(lexer); /* consume { */
            parse_object_literal(lexer, table, _tmpm, 0, 0);
            const char *_ocname = symbol_table_get_cname(table, _tmpm);
            char *val = (char*)malloc(256);
            if (!val) { free(_tmpm); continue; }
            SNPRINTF_FULL(val, (int){0}, "%c%s", '\x01', _ocname);
            VarType this_elem_type = TYPE_OBJECT;
            free(_tmpm);
            /* fall through to append logic below by jumping past simple/expression parsing */
            {
                if (schema_elem_count > 0) {
                    error_state_add(parser_errors, t1.line, t1.col,
                        "Cannot mix value elements with type-schema elements in array literal");
                    free(val); continue;
                }
                value_elem_count++;
                /* append element */
                int vlen_elem = (int)strlen(val);
                if (vpos + vlen_elem + 2 >= vcap) {
                    int nc = vcap * 2 + vlen_elem + 2;
                    char *nv = (char*)realloc(values, nc);
                    if (!nv) { free(val); break; }
                    values = nv; vcap = nc;
                }
                if (vpos > 0) values[vpos++] = '|';
                memcpy(values + vpos, val, vlen_elem);
                vpos += vlen_elem;
                values[vpos] = 0;
                free(val);
                elem_counts[depth]++;
                elem_count++;
                /* elem type inference */
                if (!elem_type_set) { elem_type = this_elem_type; elem_type_set = 1; }
                else if (elem_type != this_elem_type) {
                    if ((elem_type == TYPE_INT || elem_type == TYPE_FLOAT || elem_type == TYPE_NUM) &&
                        (this_elem_type == TYPE_INT || this_elem_type == TYPE_FLOAT || this_elem_type == TYPE_NUM)) {
                        elem_type = (elem_type == TYPE_NUM || this_elem_type == TYPE_NUM) ? TYPE_NUM : TYPE_FLOAT;
                    }
                    else if (elem_type == TYPE_STRING || this_elem_type == TYPE_STRING || elem_type == TYPE_CHAR || this_elem_type == TYPE_CHAR || elem_type == TYPE_OBJECT || this_elem_type == TYPE_OBJECT || elem_type == TYPE_ARRAY || this_elem_type == TYPE_ARRAY) elem_type = TYPE_NULL;
                    else elem_type = TYPE_NULL;
                }
            }
            continue;
        }
        char *val = (char*)malloc(256);
        if (!val) { error_state_add(parser_errors, t.line, t.col, "Out of memory"); continue; }
        val[0] = 0;
        VarType this_elem_type = TYPE_NULL;
        int is_schema_elem = 0;
        int simple_single = 0;
        if ((t1.type == TOKEN_STRING || t1.type == TOKEN_CHAR || t1.type == TOKEN_INT_LIT || t1.type == TOKEN_FLOAT_LIT) &&
            (t2.type == TOKEN_COMMA || t2.type == TOKEN_RBRACKET || t2.type == TOKEN_NEWLINE)) {
            simple_single = 1;
        } else if (t1.type == TOKEN_IDENT && (t2.type == TOKEN_COMMA || t2.type == TOKEN_RBRACKET || t2.type == TOKEN_NEWLINE)) {
            simple_single = 1;
        }
        if (simple_single) {
            lexer_next(lexer);
            if (t1.type == TOKEN_CHAR) {
                SNPRINTF_FULL(val, (int){0}, "'%s'", t1.value);
                this_elem_type = TYPE_CHAR;
            } else if (t1.type == TOKEN_INT_LIT) {
                SNPRINTF_FULL(val, (int){0}, "%s", t1.value);
                this_elem_type = TYPE_INT;
            } else if (t1.type == TOKEN_FLOAT_LIT) {
                SNPRINTF_FULL(val, (int){0}, "%s", t1.value);
                this_elem_type = TYPE_FLOAT;
            } else if (t1.type == TOKEN_STRING) {
                if (strstr(t1.value, "{(") != NULL) {
                    char *_iexpr = ltng_build_interp_expr(t1.value, table);
                    if (_iexpr) { SNPRINTF_FULL(val, (int){0}, "%c%s", '\x01', _iexpr); free(_iexpr); }
                    else { SNPRINTF_FULL(val, (int){0}, "%s", t1.value); }
                } else {
                    SNPRINTF_FULL(val, (int){0}, "%s", t1.value);
                }
                this_elem_type = TYPE_STRING;
            } else if (t1.type == TOKEN_IDENT && is_bool_value(t1.value)) {
                if (strcmp(t1.value, "true") == 0 || strcmp(t1.value, "t") == 0)
                    SNPRINTF_FULL(val, (int){0}, "true");
                else
                    SNPRINTF_FULL(val, (int){0}, "false");
                this_elem_type = TYPE_BOOL;
            } else if (t1.type == TOKEN_IDENT && is_type_keyword(t1.value)) {
                /* Type-schema element: [int, float, string, bool, char, obj] */
                VarType _st = type_keyword_to_vartype(t1.value);
                if (_st == TYPE_VOID || _st == TYPE_ARRAY) {
                    error_state_add(parser_errors, t1.line, t1.col,
                        "Unsupported type in array type schema");
                    free(val); continue;
                }
                schema_allowed_types |= (1 << (int)_st);
                schema_elem_count++;
                this_elem_type = _st;
                is_schema_elem = 1;
                val[0] = 0; /* no runtime value */
            } else if (t1.type == TOKEN_IDENT) {
                char *m = mangle_name_alloc(t1.value);
                if (symbol_table_has(table, m) || symbol_table_has(table, t1.value)) {
                    const char *symn = symbol_table_has(table, m) ? m : t1.value;
                    const char *cname = symbol_table_get_cname(table, symn);
                    VarType _vt = symbol_table_get(table, symn);
                    SNPRINTF_FULL(val, (int){0}, "%c%s", '\x01', cname);
                    if (_vt == TYPE_OBJECT) this_elem_type = TYPE_OBJECT;
                    else if (_vt == TYPE_ARRAY) this_elem_type = TYPE_ARRAY;
                    else this_elem_type = _vt;
                } else {
                    error_state_add(parser_errors, t1.line, t1.col,
                        "Undeclared identifier in array literal; use a declared variable, or quote strings with \"...\" and chars with '...'");
                    free(m); free(val); continue;
                }
                free(m);
            } else {
                SNPRINTF_FULL(val, (int){0}, "%s", t1.value);
                this_elem_type = TYPE_NULL;
            }
        } else {
            /* Parse as expression element (supports conversion calls, arithmetic, calls, etc.) */
            char *expr = (char*)malloc(256); int expr_cap256 = 256;
            if (!expr) { free(val); error_state_add(parser_errors, t1.line, t1.col, "Out of memory"); continue; }
            expr[0] = 0;
            VarType etype = collect_expression(lexer, table, &expr, &expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
            if (expr[0] == '"') {
                /* C string literal result: store raw content (codegen will quote/escape) */
                size_t elen = strlen(expr);
                if (elen >= 2 && expr[elen-1] == '"') {
                    expr[elen-1] = '\0';
                    SNPRINTF_FULL(val, (int){0}, "%s", expr + 1);
                } else {
                    SNPRINTF_FULL(val, (int){0}, "%c%s", '\x01', expr);
                }
                this_elem_type = TYPE_STRING;
            } else if (etype == TYPE_STRING || etype == TYPE_OBJECT || etype == TYPE_ARRAY || etype == TYPE_CHAR) {
                SNPRINTF_FULL(val, (int){0}, "%c%s", '\x01', expr);
                this_elem_type = TYPE_STRING;
            } else if (etype == TYPE_BOOL) {
                char *wrapped = _ltng_cfmt("((%s)?\"true\":\"false\")", expr);
                if (wrapped) { SNPRINTF_FULL(val, (int){0}, "%c%s", '\x01', wrapped); free(wrapped); }
                this_elem_type = TYPE_BOOL;
            } else {
                char *wrapped = (etype == TYPE_FLOAT || etype == TYPE_NUM)
                    ? _ltng_cfmt("_ltng_ad((double)(%s))", expr)
                    : _ltng_cfmt("_ltng_ad((double)(long long)(%s))", expr);
                if (wrapped) { SNPRINTF_FULL(val, (int){0}, "%c%s", '\x01', wrapped); free(wrapped); }
                this_elem_type = (etype == TYPE_FLOAT) ? TYPE_FLOAT : (etype == TYPE_NUM ? TYPE_NUM : TYPE_INT);
            }
            free(expr);
        }
        if (is_schema_elem) {
            if (value_elem_count > 0) {
                error_state_add(parser_errors, t1.line, t1.col,
                    "Cannot mix type-schema elements with value elements in array literal");
                free(val); continue;
            }
            /* schema element: no runtime value appended */
            free(val);
            continue;
        } else {
            if (schema_elem_count > 0) {
                error_state_add(parser_errors, t1.line, t1.col,
                    "Cannot mix value elements with type-schema elements in array literal");
                free(val); continue;
            }
            value_elem_count++;
        }
        /* Merge element type for homogeneous numeric inference (Step 4). */
        if (!elem_type_set) {
            elem_type = this_elem_type;
            elem_type_set = 1;
        } else if (elem_type != TYPE_NULL) {
            if (this_elem_type == TYPE_NULL) {
                elem_type = TYPE_NULL;
            } else if (elem_type == this_elem_type) {
                /* same type */
            } else if ((elem_type == TYPE_INT || elem_type == TYPE_FLOAT || elem_type == TYPE_NUM) &&
                       (this_elem_type == TYPE_INT || this_elem_type == TYPE_FLOAT || this_elem_type == TYPE_NUM)) {
                elem_type = (elem_type == TYPE_NUM || this_elem_type == TYPE_NUM) ? TYPE_NUM : TYPE_FLOAT;
            } else {
                elem_type = TYPE_NULL; /* mixed/incompatible */
            }
        }
        int vlen = (int)strlen(val);
        { int need = vpos + vlen + 2; if (need >= vcap) { int nc = vcap; while (nc <= need) nc *= 2; char *nv = (char*)realloc(values, (size_t)nc); if (nv) { values = nv; vcap = nc; } }
          if (vpos + vlen + 1 < vcap) {
            if (vpos > 0) values[vpos++] = '|';
            memcpy(values + vpos, val, vlen);
            vpos += vlen;
          }
        }
        values[vpos] = '\0';
        elem_count++;
        elem_counts[depth]++;
        if (elem_counts[depth] > max_elem_counts[depth]) {
            max_elem_counts[depth] = elem_counts[depth];
        }
    }

    /* Compute dimensions:
       For depth d (1-indexed, d < max_depth): dims[d-1] = max_child_counts[d]
       For depth == max_depth: dims[max_depth-1] = max_elem_counts[max_depth] */
    int dim_count = max_depth;
    if (dim_count < 1) dim_count = 1;

    int *dims = malloc(dim_count * sizeof(int));
    if (dim_count == 1) {
        dims[0] = elem_count;
    } else {
        for (int d = 1; d < dim_count; d++) {
            dims[d - 1] = max_child_counts[d];
        }
        dims[dim_count - 1] = max_elem_counts[dim_count];
    }

    free(elem_counts);
    free(max_elem_counts);
    free(child_counts);
    free(max_child_counts);

    node->array_dim_count = dim_count;
    node->array_dims = dims;
    node->array_elem_count = elem_count;
    node->array_elem_type = elem_type_set ? elem_type : TYPE_NULL;
    node->array_allowed_types = schema_allowed_types;
    if (schema_elem_count > 0 && value_elem_count == 0) {
        /* pure type-schema: empty typed array, e.g. [int, string] */
        if (node->array_elem_type == TYPE_NULL) {
            /* if exactly one allowed type, set it as elem_type */
            int _cnt = 0; VarType _st2 = TYPE_NULL;
            for (int _ti = 0; _ti <= (int)TYPE_VOID; _ti++) { if (schema_allowed_types & (1 << _ti)) { _cnt++; _st2 = (VarType)_ti; } }
            if (_cnt == 1) node->array_elem_type = _st2;
        }
    }
    { free(node->value); node->value = ltng_strdup(values); }
    free(values);

    return 1;
}



int expr_is_string_value(const char *expr) {
    const char *p = expr;
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    if (*p == '\0') return 0;
    /* Unwrap simple outer parentheses around the whole expression */
    const char *pend = p + strlen(p);
    while (*p == '(') {
        if (p[1] == '{') break; /* statement expression */
        int d = 0, inq = 0; char qc = 0; const char *endp = NULL;
        for (const char *q = p; q < pend; q++) {
            if (inq) { if (*q == '\\' && q[1] && q+1 < pend) { q++; continue; } if (*q == qc) inq = 0; continue; }
            if (*q == '"' || *q == '\'') { inq = 1; qc = *q; continue; }
            if (*q == '(') d++;
            else if (*q == ')') { d--; if (d == 0) { endp = q; break; } }
        }
        if (!endp) break;
        const char *after = endp + 1;
        while (after < pend && (*after == ' ' || *after == '\t' || *after == '\n')) after++;
        if (after == pend) {
            p++;
            pend = endp;
            while (*p == ' ' || *p == '\t' || *p == '\n') p++;
            while (pend > p && (pend[-1] == ' ' || pend[-1] == '\t' || pend[-1] == '\n')) pend--;
            continue;
        }
        break;
    }
    size_t _ibsz = (size_t)(pend - p); char *inner_buf = (char*)malloc(_ibsz + 1); if(!inner_buf) return 0;
    size_t ilen = (size_t)(pend - p);
    /* ilen already bounded by alloc */
    memcpy(inner_buf, p, ilen);
    inner_buf[ilen] = '\0';
    p = inner_buf;

    /* String literal */
    if (*p == '"') return 1;
    /* Numeric literal */
    {
        const char *q = p;
        if (*q == '-' || *q == '+') q++;
        int has_digit = 0, all_num = 1;
        while (*q) {
            if (isdigit((unsigned char)*q)) { has_digit = 1; q++; }
            else if (*q == '.' && has_digit) { q++; }
            else { all_num = 0; break; }
        }
        if (all_num && has_digit) return 0;
    }
    /* Known numeric conversion wrappers / casts => numeric */
    if (strncmp(p, "atoi(", 5) == 0 || strncmp(p, "atoll(", 6) == 0 || strncmp(p, "atof(", 5) == 0)
        { free(inner_buf); return 0; }
    if (strncmp(p, "(long long)", 11) == 0 || strncmp(p, "(int)", 5) == 0 ||
        strncmp(p, "(double)", 8) == 0 || strncmp(p, "(float)", 7) == 0)
        { free(inner_buf); return 0; }
    if (strncmp(p, "_ltng_from_double(", 18) == 0 || strncmp(p, "_ltng_from_int(", 15) == 0 ||
        strncmp(p, "_ltng_ad(", 9) == 0)
        { free(inner_buf); return 0; }
    /* Bool numeric forms */
    if (strstr(p, "[0]=='t'") != NULL || strstr(p, "[0]=='T'") != NULL) return 0;
    /* Known string-producing helpers/exprs (not generic buffers like _ltng_retbuf/_ltng_ad) */
    if (strstr(p, "_ltng_add_sn(") || strstr(p, "_ltng_repeat(") ||
        strstr(p, "_ltng_as(") || strstr(p, "_ltng_concat(") ||
        strstr(p, "_ltng_oret_"))
        { free(inner_buf); return 1; }
    /* Statement expression that builds strings */
    if (strncmp(p, "({", 2) == 0) {
        if (strstr(p, "_ltng_add_sn") || strstr(p, "_ltng_repeat") ||
            strstr(p, "_ltng_as(") || strstr(p, "_ltng_concat") ||
            strstr(p, "_ltng_oret_"))
            return 1;
        if (strstr(p, "/*ltngobj:")) { free(inner_buf); return 1; }
        if (strstr(p, "char _ltc") || strstr(p, "char _ltm"))
            return 1;
        { free(inner_buf); return 0; }
    }
    /* Bare identifier => char buffer (string var emitted raw, numeric as atoi/atoll/atof) */
    {
        const char *q = p;
        if (*q == '_' || isalpha((unsigned char)*q)) {
            while (*q && (isalnum((unsigned char)*q) || *q == '_')) q++;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '\0') return 1;
        }
    }
    /* Numeric conversion calls/wrappers anywhere => numeric expression */
    if (strstr(p, "atof(") || strstr(p, "atoi(") || strstr(p, "atoll(") ||
        strstr(p, "_ltng_from_double(") || strstr(p, "_ltng_from_int(") || strstr(p, "_ltng_ad("))
        { free(inner_buf); return 0; }
    /* Contains C string literals => string expression */
    if (strchr(p, '"') != NULL) return 1;
    /* Other specific string helpers */
    if (strstr(p, "_ltng_add_sn") || strstr(p, "_ltng_repeat") || strstr(p, "_ltng_oret_"))
        { free(inner_buf); return 1; }
    /* No string indicators: detect string concat/repeat of bare identifiers */
    {
        int has_op = 0, has_ident = 0;
        for (const char *q = p; *q; q++) {
            unsigned char c = (unsigned char)*q;
            if (c=='+' || c=='*') has_op = 1;
            if (isalpha(c) || c == '_') has_ident = 1;
        }
        if (has_op && has_ident) return 1;
    }
    /* Pure numeric expression */
    {
        int all_num_expr = 1, has_num_char = 0;
        for (const char *q = p; *q; q++) {
            unsigned char c = (unsigned char)*q;
            if (isdigit(c) || c=='+' || c=='-' || c=='*' || c=='/' || c=='%' ||
                c=='(' || c==')' || c==' ' || c=='\t' || c=='.') { has_num_char = 1; }
            else { all_num_expr = 0; break; }
        }
        if (all_num_expr && has_num_char) return 0;
    }
    /* Generic function calls / unknown => not treated as string by default */
    { free(inner_buf); return 0; }
}
void trim_c_expr(char *s) {
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0 && (s[len-1] == ' ' || s[len-1] == '\t' || s[len-1] == '\n')) { s[--len] = '\0'; }
}

/* Normalize a value subexpression that may be a string concat/repeat. */
void normalize_value_expr(char **bufp, int *cap, int array_access_used, SymbolTable *table) {
    trim_c_expr(*bufp);
    if (!(*bufp)[0]) return;
    int has_plus = 0, has_star = 0, in = 0; char qc = 0;
    for (const char *p = *bufp; *p; p++) {
        if (in) { if (*p == '\\' && p[1]) { p++; continue; } if (*p == qc) in = 0; continue; }
        if (*p == '"' || *p == '\'') { in = 1; qc = *p; continue; }
        if (*p == '+') has_plus = 1;
        if (*p == '*') has_star = 1;
    }
    if (has_plus || has_star) {
        if (expr_is_string_value(*bufp) ||
            strchr(*bufp, '"') || strstr(*bufp, "_ltng_add_sn") || strstr(*bufp, "_ltng_repeat") ||
            strstr(*bufp, "_ltng_as(") || strstr(*bufp, "_ltng_ad(")) {
            normalize_string_expr(bufp, cap, array_access_used, table);
        }
    }
}

int split_top_level(const char *s, const char *op, char **leftp, int *lcap, char **rightp, int *rcap) {
    int oplen = (int)strlen(op);
    int found = -1;
    int d = 0, in = 0; char qc = 0;
    for (int i = 0; s[i]; i++) {
        char c = s[i];
        if (in) { if (c == '\\' && s[i+1]) { i++; continue; } if (c == qc) in = 0; continue; }
        if (c == '"' || c == '\'') { in = 1; qc = c; continue; }
        if (c == '(' || c == '{' || c == '[') { d++; continue; }
        if (c == ')' || c == '}' || c == ']') { if (d > 0) d--; continue; }
        if (d == 0 && strncmp(s + i, op, oplen) == 0) {
            if (oplen == 1) {
                if (op[0] == '<' && s[i+1] == '=') continue;
                if (op[0] == '>' && s[i+1] == '=') continue;
                if (op[0] == '!' && s[i+1] == '=') continue;
                if (op[0] == '=' && s[i+1] == '=') continue;
                if (op[0] == '&' && s[i+1] == '&') continue;
                if (op[0] == '|' && s[i+1] == '|') continue;
            }
            found = i;
        }
    }
    if (found < 0) return 0;
    int llen = found;
    _expr_ensure(leftp, lcap, llen + 1);
    memcpy(*leftp, s, llen); (*leftp)[llen] = '\0';
    int rlen = (int)strlen(s + found + oplen);
    _expr_ensure(rightp, rcap, rlen + 1);
    memcpy(*rightp, s + found + oplen, rlen + 1);
    trim_c_expr(*leftp); trim_c_expr(*rightp);
    return 1;
}

void normalize_mixed_expr(char **bufp, int *cap, int array_access_used, SymbolTable *table);

void normalize_or_expr(char **bufp, int *cap, int array_access_used, SymbolTable *table) {
    int left_cap=4096,right_cap=4096;
    char *left = (char*)malloc(left_cap); char *right = (char*)malloc(right_cap);
    if(!left||!right){free(left);free(right);return;} left[0]=0; right[0]=0;
    if (split_top_level(*bufp, "||", &left, &left_cap, &right, &right_cap)) {
        normalize_mixed_expr(&left, &left_cap, array_access_used, table);
        normalize_mixed_expr(&right, &right_cap, array_access_used, table);
        BUF_SET(bufp, cap, "(%s) || (%s)", left, right);
        free(left); free(right);
        return;
    }
    /* try && */
    if (split_top_level(*bufp, "&&", &left, &left_cap, &right, &right_cap)) {
        normalize_mixed_expr(&left, &left_cap, array_access_used, table);
        normalize_mixed_expr(&right, &right_cap, array_access_used, table);
        BUF_SET(bufp, cap, "(%s) && (%s)", left, right);
        free(left); free(right);
        return;
    }
    /* comparisons: == != <= >= < > (check two-char first) */
    const char *ops[] = {"==", "!=", "<=", ">=", "<", ">", NULL};
    for (int i = 0; ops[i]; i++) {
        if (split_top_level(*bufp, ops[i], &left, &left_cap, &right, &right_cap)) {
            int is_str_cmp = 0;
            if (strcmp(ops[i], "==") == 0 || strcmp(ops[i], "!=") == 0) {
                char *ltmp = ltng_strdup(left ? left : ""); char *rtmp = ltng_strdup(right ? right : "");
                if(!ltmp||!rtmp){free(ltmp);free(rtmp);} else {
                trim_c_expr(ltmp); trim_c_expr(rtmp);
                int lv = expr_is_string_value(ltmp);
                int rv = expr_is_string_value(rtmp);
                /* Numeric conversion helpers produce numeric values; compare numerically */
                if ((strstr(ltmp, "_ltng_from_double(") || strstr(ltmp, "_ltng_from_int(") || strstr(ltmp, "_ltng_ad(") ||
                     strstr(ltmp, "atof(") || strstr(ltmp, "atoi(") || strstr(ltmp, "atoll(")) &&
                    (strstr(rtmp, "_ltng_from_double(") || strstr(rtmp, "_ltng_from_int(") || strstr(rtmp, "_ltng_ad(") ||
                     strstr(rtmp, "atof(") || strstr(rtmp, "atoi(") || strstr(rtmp, "atoll(") ||
                     ((*rtmp=='-'||*rtmp=='+'||isdigit((unsigned char)*rtmp))))) {
                    is_str_cmp = 0;
                } else if ((strstr(rtmp, "_ltng_from_double(") || strstr(rtmp, "_ltng_from_int(") || strstr(rtmp, "_ltng_ad(") ||
                            strstr(rtmp, "atof(") || strstr(rtmp, "atoi(") || strstr(rtmp, "atoll(")) &&
                           (strstr(ltmp, "_ltng_from_double(") || strstr(ltmp, "_ltng_from_int(") || strstr(ltmp, "_ltng_ad(") ||
                            strstr(ltmp, "atof(") || strstr(ltmp, "atoi(") || strstr(ltmp, "atoll(") ||
                            ((*ltmp=='-'||*ltmp=='+'||isdigit((unsigned char)*ltmp))))) {
                    is_str_cmp = 0;
                } else if (lv || rv) {
                    /* Bool-ternary int expressions (e.g. (cond?1:0)) compared with 0/1 are numeric comparisons */
                    int l_bool_tern = (strstr(ltmp,"?1:0")!=NULL || strstr(ltmp,"? 1:0")!=NULL || strstr(ltmp,"?1 : 0")!=NULL || strstr(ltmp,"? 1 : 0")!=NULL);
                    int r_bool_tern = (strstr(rtmp,"?1:0")!=NULL || strstr(rtmp,"? 1:0")!=NULL || strstr(rtmp,"?1 : 0")!=NULL || strstr(rtmp,"? 1 : 0")!=NULL);
                    const char *ltp = ltmp; while(*ltp=='('||*ltp==' '||*ltp=='\t') ltp++;
                    const char *rtp = rtmp; while(*rtp=='('||*rtp==' '||*rtp=='\t') rtp++;
                    int l_num01 = (strcmp(ltp,"0")==0 || strcmp(ltp,"1")==0);
                    int r_num01 = (strcmp(rtp,"0")==0 || strcmp(rtp,"1")==0);
                    if ((l_bool_tern && r_num01) || (r_bool_tern && l_num01))
                        is_str_cmp = 0;
                    else
                        is_str_cmp = 1;
                }
                free(ltmp); free(rtmp); }
            }
            /* Object equality: known object vars are compared by identity (var name), not backing string. */
            if ((strcmp(ops[i], "==") == 0 || strcmp(ops[i], "!=") == 0)) {
                char *_ol = ltng_strdup(left ? left : ""); char *_or2 = ltng_strdup(right ? right : "");
                if(_ol && _or2){ trim_c_expr(_ol); trim_c_expr(_or2);
                    ObjSchema *_osl = obj_lookup(_ol); ObjSchema *_osr = obj_lookup(_or2);
                    if(_osl && _osr){
                        int _same = (strcmp(_ol,_or2)==0);
                                                int _res = (strcmp(ops[i],"!=")==0) ? (_same ? 0 : 1) : (_same ? 1 : 0);
                        if (_res) BUF_SET(bufp, cap, "(1==1)");
                        else BUF_SET(bufp, cap, "(1==0)");
                        free(_ol); free(_or2); free(left); free(right);
                        return;
                    }
                }
                free(_ol); free(_or2);
            }
            if (is_str_cmp) {
                /* But if it's actually a numeric-conversion helper vs numeric literal/value, compare numerically */
                {
                    char *lt = ltng_strdup(left ? left : ""); char *rt = ltng_strdup(right ? right : "");
                    if(lt&&rt){ trim_c_expr(lt); trim_c_expr(rt);
                    int lnumh = (strstr(lt,"_ltng_from_double(")||strstr(lt,"_ltng_from_int(")||strstr(lt,"_ltng_ad(")||strstr(lt,"_LTNG_FMOD_D(")||strstr(lt,"_LTNG_DIV_D(")||strstr(lt,"atof(")||strstr(lt,"atoi(")||strstr(lt,"atoll(")||strstr(lt,"_ltng_strict_toint(")||strstr(lt,"_ltng_strict_tofloat("));
                    int rnumh = (strstr(rt,"_ltng_from_double(")||strstr(rt,"_ltng_from_int(")||strstr(rt,"_ltng_ad(")||strstr(rt,"_LTNG_FMOD_D(")||strstr(rt,"_LTNG_DIV_D(")||strstr(rt,"atof(")||strstr(rt,"atoi(")||strstr(rt,"atoll(")||strstr(rt,"_ltng_strict_toint(")||strstr(rt,"_ltng_strict_tofloat("));
                    const char *lq2=lt; while(*lq2==' '||*lq2=='\t') lq2++; const char *rq2=rt; while(*rq2==' '||*rq2=='\t') rq2++;
                    int lnl = (*lq2=='-'||*lq2=='+'||isdigit((unsigned char)*lq2));
                    int rnl = (*rq2=='-'||*rq2=='+'||isdigit((unsigned char)*rq2));
                    if ((lnumh && (rnumh || rnl)) || (rnumh && (lnumh || lnl))) {
                        normalize_value_expr(&left, &left_cap, array_access_used, table);
                        normalize_value_expr(&right, &right_cap, array_access_used, table);
                        BUF_SET(bufp, cap, "(%s) %s (%s)", left, ops[i], right);
                        free(lt); free(rt); free(left); free(right);
                        return;
                    }
                    } free(lt); free(rt);
                }
                /* Normalize both sides as string expressions (handle + / * concat/repeat) */
                /* In string comparison context, + / * on bare-buffer operands are string ops */
                {
                    int hp=0,hs=0,in=0; char qc=0;
                    for(const char *p=left;*p;p++){ if(in){if(*p=='\\'&&p[1]){p++;continue;} if(*p==qc)in=0; continue;} if(*p=='"'||*p=='\''){in=1;qc=*p;continue;} if(*p=='+')hp=1; if(*p=='*')hs=1; }
                    if(hp||hs) normalize_string_expr(&left,&left_cap,array_access_used, table);
                }
                {
                    int hp=0,hs=0,in=0; char qc=0;
                    for(const char *p=right;*p;p++){ if(in){if(*p=='\\'&&p[1]){p++;continue;} if(*p==qc)in=0; continue;} if(*p=='"'||*p=='\''){in=1;qc=*p;continue;} if(*p=='+')hp=1; if(*p=='*')hs=1; }
                    if(hp||hs) normalize_string_expr(&right,&right_cap,array_access_used, table);
                }
                normalize_value_expr(&left, &left_cap, array_access_used, table);
                normalize_value_expr(&right, &right_cap, array_access_used, table);
                /* Ensure numeric literals are quoted for strcmp */
                {
                    char *lq = ltng_strdup(left ? left : ""); char *rq = ltng_strdup(right ? right : "");
                    if(!lq||!rq){free(lq);free(rq);} else {
                    const char *lp = left; while (*lp==' '||*lp=='\t') lp++;
                    const char *rp = right; while (*rp==' '||*rp=='\t') rp++;
                    int ln = 0, rn = 0;
                    {
                        const char *q = lp;
                        while (*q=='(' || *q==' '||*q=='\t') q++;
                        if (*q=='-'||*q=='+') q++;
                        if (isdigit((unsigned char)*q)) { ln = 1; while (*q) { if (*q==')'||*q==' '||*q=='\t') { q++; continue; } if (!isdigit((unsigned char)*q) && *q!='.') { ln = 0; break; } q++; } }
                    }
                    {
                        const char *q = rp;
                        while (*q=='(' || *q==' '||*q=='\t') q++;
                        if (*q=='-'||*q=='+') q++;
                        if (isdigit((unsigned char)*q)) { rn = 1; while (*q) { if (*q==')'||*q==' '||*q=='\t') { q++; continue; } if (!isdigit((unsigned char)*q) && *q!='.') { rn = 0; break; } q++; } }
                    }
                    if (ln) { char *_t=_ltng_cfmt("\"%s\"", lp); if(_t){free(lq); lq=_t;} } else { char *_t=ltng_strdup(left?left:""); if(_t){free(lq); lq=_t;} }
                    if (rn) { char *_t=_ltng_cfmt("\"%s\"", rp); if(_t){free(rq); rq=_t;} } else { char *_t=ltng_strdup(right?right:""); if(_t){free(rq); rq=_t;} }
                    {
                        int lnumh = (strstr(left,"_ltng_from_double(")||strstr(left,"_ltng_from_int(")||strstr(left,"_ltng_ad(")||strstr(left,"_LTNG_FMOD_D(")||strstr(left,"_LTNG_DIV_D(")||strstr(left,"atof(")||strstr(left,"atoi(")||strstr(left,"atoll(")||strstr(left,"_ltng_strict_toint(")||strstr(left,"_ltng_strict_tofloat("));
                        int rnumh = (strstr(right,"_ltng_from_double(")||strstr(right,"_ltng_from_int(")||strstr(right,"_ltng_ad(")||strstr(right,"_LTNG_FMOD_D(")||strstr(right,"_LTNG_DIV_D(")||strstr(right,"atof(")||strstr(right,"atoi(")||strstr(right,"atoll(")||strstr(right,"_ltng_strict_toint(")||strstr(right,"_ltng_strict_tofloat("));
                        /* Numeric expression compared with quoted numeric string literal: compare numerically */
                        int lq_qnumlit = 0, rq_qnumlit = 0;
                        {
                            const char *lpq = lq; while (*lpq==' '||*lpq=='\t') lpq++;
                            if (*lpq=='"') { const char *p=lpq+1; if(*p=='+'||*p=='-') p++; int hd=0,ok=1,dot=0; while(*p && *p!='"'){ if(isdigit((unsigned char)*p)) hd=1; else if(*p=='.'&&!dot) dot=1; else {ok=0;break;} p++; } if(*p=='"' && hd && ok && p[1]=='\0') lq_qnumlit=1; }
                            const char *rpq = rq; while (*rpq==' '||*rpq=='\t') rpq++;
                            if (*rpq=='"') { const char *p=rpq+1; if(*p=='+'||*p=='-') p++; int hd=0,ok=1,dot=0; while(*p && *p!='"'){ if(isdigit((unsigned char)*p)) hd=1; else if(*p=='.'&&!dot) dot=1; else {ok=0;break;} p++; } if(*p=='"' && hd && ok && p[1]=='\0') rq_qnumlit=1; }
                        }
                        if ((lnumh && (rnumh || rn || rq_qnumlit)) || (rnumh && (lnumh || ln || lq_qnumlit))) {
                            /* if side is quoted numeric literal string, unquote for numeric compare */
                            char *lcmp = ltng_strdup(left?left:""); char *rcmp = ltng_strdup(right?right:"");
                            if(lcmp&&rcmp){
                            if (lq_qnumlit) { const char *p=lq; while(*p==' '||*p=='\t') p++; if(*p=='"'){ size_t n=strlen(p); if(n>=2 && p[n-1]=='"'){ char *_nc=_ltng_cfmt("%.*s",(int)(n-2),p+1); if(_nc){free(lcmp);lcmp=_nc;} } } }
                            if (rq_qnumlit) { const char *p=rq; while(*p==' '||*p=='\t') p++; if(*p=='"'){ size_t n=strlen(p); if(n>=2 && p[n-1]=='"'){ char *_nc=_ltng_cfmt("%.*s",(int)(n-2),p+1); if(_nc){free(rcmp);rcmp=_nc;} } } }
                            BUF_SET(bufp, cap, "(%s) %s (%s)", lcmp, ops[i], rcmp);
                            }
                            free(lcmp); free(rcmp);
                        } else {
                            /* Ensure numeric helper expressions become string expressions for strcmp */
                            char *lsc = ltng_strdup(lq?lq:""); char *rsc = ltng_strdup(rq?rq:"");
                            if(!lsc||!rsc){
                                free(lsc); free(rsc);
                                BUF_SET(bufp, cap, "strcmp(%s, %s) %s 0", lq, rq, ops[i]);
                            } else {
                                if (lnumh) {
                                    int is_f = (strstr(left,"atof(")||strstr(left,"_ltng_from_double(")||strstr(left,"_ltng_ad(")||strstr(left,"_LTNG_FMOD_D(")||strstr(left,"_LTNG_DIV_D("));
                                    int is_s = (strstr(left,"_ltng_v_cstr(") != NULL);
                                    if (is_s) {
                                        char *_t=_ltng_cfmt("%s", left);
                                        if(_t){free(lsc); lsc=_t;}
                                    } else if (is_f)
                                        { char *_t=_ltng_cfmt("({ _ltng_retbuf_fmt(\"%%g\",(double)(%s)); })", left); if(_t){free(lsc); lsc=_t;} }
                                    else
                                        { char *_t=_ltng_cfmt("({ _ltng_retbuf_fmt(\"%%lld\",(long long)(%s)); })", left); if(_t){free(lsc); lsc=_t;} }
                                }
                                if (rnumh) {
                                    int is_f = (strstr(right,"atof(")||strstr(right,"_ltng_from_double(")||strstr(right,"_ltng_ad(")||strstr(right,"_LTNG_FMOD_D(")||strstr(right,"_LTNG_DIV_D("));
                                    int is_s = (strstr(right,"_ltng_v_cstr(") != NULL);
                                    if (is_s) {
                                        char *_t=_ltng_cfmt("%s", right);
                                        if(_t){free(rsc); rsc=_t;}
                                    } else if (is_f)
                                        { char *_t=_ltng_cfmt("({ _ltng_retbuf_fmt(\"%%g\",(double)(%s)); })", right); if(_t){free(rsc); rsc=_t;} }
                                    else
                                        { char *_t=_ltng_cfmt("({ _ltng_retbuf_fmt(\"%%lld\",(long long)(%s)); })", right); if(_t){free(rsc); rsc=_t;} }
                                }
                                if (strcmp(ops[i], "==") == 0)
                                    BUF_SET(bufp, cap, "(strcmp(%s, %s) == 0)", lsc, rsc);
                                else
                                    BUF_SET(bufp, cap, "(strcmp(%s, %s) != 0)", lsc, rsc);
                                free(lsc); free(rsc);
                            }
                        }
                        /* fallback: numeric helper compared to numeric string literal should be numeric */
                        {
                                                        if ((strstr(lq,"_ltng_from_double(")||strstr(lq,"_ltng_from_int(")||strstr(lq,"_ltng_ad(")) && rq[0]=='"') {
                                /* rq is "num" */
                                char *qe2=strchr(rq+1,'"'); size_t _nl = qe2 ? (size_t)(qe2-(rq+1)) : strlen(rq+1); char *num = (char*)malloc(_nl+1); if(num){ memcpy(num,rq+1,_nl); num[_nl]=0;
                                int ok=1; char *nn=num; if(*nn=='-'||*nn=='+') nn++; if(!*nn) ok=0; for(char*t=nn;*t;t++){ if(!isdigit((unsigned char)*t)&&*t!='.') {ok=0;break;} }
                                if(ok) BUF_SET(bufp, cap, "(%s) %s (%s)", left, ops[i], num);
                                free(num); }
                            } else if ((strstr(rq,"_ltng_from_double(")||strstr(rq,"_ltng_from_int(")||strstr(rq,"_ltng_ad(")) && lq[0]=='"') {
                                char *qe3=strchr(lq+1,'"'); size_t _nl2 = qe3 ? (size_t)(qe3-(lq+1)) : strlen(lq+1); char *num = (char*)malloc(_nl2+1); if(num){ memcpy(num,lq+1,_nl2); num[_nl2]=0;
                                int ok=1; char *nn=num; if(*nn=='-'||*nn=='+') nn++; if(!*nn) ok=0; for(char*t=nn;*t;t++){ if(!isdigit((unsigned char)*t)&&*t!='.') {ok=0;break;} }
                                if(ok) BUF_SET(bufp, cap, "(%s) %s (%s)", num, ops[i], right);
                                free(num); }
                            } else {
                                /* bool/int ternary expr compared with quoted "0"/"1" numeric literal: compare numerically */
                                int lq_qnum = (lq[0]=='"' && (strcmp(lq,"\"0\"")==0 || strcmp(lq,"\"1\"")==0));
                                int rq_qnum = (rq[0]=='"' && (strcmp(rq,"\"0\"")==0 || strcmp(rq,"\"1\"")==0));
                                int l_tern = (strstr(lq,"?1:0")!=NULL || strstr(lq,"? 1 : 0")!=NULL);
                                int r_tern = (strstr(rq,"?1:0")!=NULL || strstr(rq,"? 1 : 0")!=NULL);
                                if (lq_qnum && r_tern) BUF_SET(bufp, cap, "(%s) %s (%s)", lq[1]=='1'?"1":"0", ops[i], rq);
                                else if (rq_qnum && l_tern) BUF_SET(bufp, cap, "(%s) %s (%s)", lq, ops[i], rq[1]=='1'?"1":"0");
                            }
                        }
                    }
                    free(lq); free(rq); }
                }
            } else {
                normalize_value_expr(&left, &left_cap, array_access_used, table);
                normalize_value_expr(&right, &right_cap, array_access_used, table);
                /* Unwrap numeric-string helper results for numeric comparisons */
                {
                    char *sides[2] = {left, right};
                    for (int si = 0; si < 2; si++) {
                        char *s = sides[si];
                        char *p = s; while (*p==' '||*p=='\t') p++;
                        if (strncmp(p, "_ltng_from_double(_ltng_retbuf(), ", 34) == 0) {
                            /* extract inner expr up to matching final ) */
                            const char *inner = p + 34;
                            const char *end = s + strlen(s);
                            if (end > p && *(end-1) == ')') {
                                size_t n = (size_t)((end-1) - inner);
                                char *tmp = (char*)malloc(n+1);
                                if(tmp){ memcpy(tmp, inner, n); tmp[n] = 0;
                                memmove(s, tmp, strlen(tmp)+1); free(tmp); }
                            }
                        } else if (strncmp(p, "_ltng_from_int(_ltng_retbuf(), ", 32) == 0) {
                            const char *inner = p + 32;
                            const char *end = s + strlen(s);
                            if (end > p && *(end-1) == ')') {
                                size_t n = (size_t)((end-1) - inner);
                                char *tmp = (char*)malloc(n+1);
                                if(tmp){ memcpy(tmp, inner, n); tmp[n] = 0;
                                memmove(s, tmp, strlen(tmp)+1); free(tmp); }
                            }
                        } else if (strncmp(p, "_ltng_ad(", 9) == 0) {
                            const char *inner = p + 9;
                            const char *end = s + strlen(s);
                            if (end > p && *(end-1) == ')') {
                                size_t n = (size_t)((end-1) - inner);
                                char *tmp = (char*)malloc(n+1);
                                if(tmp){ memcpy(tmp, inner, n); tmp[n] = 0;
                                memmove(s, tmp, strlen(tmp)+1); free(tmp); }
                            }
                        }
                    }
                }
                /* Handle char*-returning calls compared with numeric literals: compare as strings */
                if (strcmp(ops[i], "==") == 0 || strcmp(ops[i], "!=") == 0) {
                    int ln = 0, rn = 0, lc = 0, rc = 0;
                    {
                        const char *q = left; while (*q==' '||*q=='\t') q++;
                        if (*q=='-'||*q=='+') q++;
                        if (isdigit((unsigned char)*q)) { ln = 1; while (*q) { if (!isdigit((unsigned char)*q) && *q!='.') { ln = 0; break; } q++; } }
                        q = right; while (*q==' '||*q=='\t') q++;
                        if (*q=='-'||*q=='+') q++;
                        if (isdigit((unsigned char)*q)) { rn = 1; while (*q) { if (!isdigit((unsigned char)*q) && *q!='.') { rn = 0; break; } q++; } }
                        q = left; while (*q==' '||*q=='\t') q++;
                        if (*q=='_'||isalpha((unsigned char)*q)) {
                            const char *fn = q;
                            while (*q && (isalnum((unsigned char)*q)||*q=='_')) q++;
                            int fnlen = (int)(q - fn);
                            while (*q==' '||*q=='\t') q++;
                            if (*q=='(') {
                                /* Exclude numeric conversion / numeric-string helpers */
                                if (!((fnlen==4 && strncmp(fn,"atoi",4)==0) ||
                                      (fnlen==4 && strncmp(fn,"atof",4)==0) ||
                                      (fnlen==5 && strncmp(fn,"atoll",5)==0) ||
                                      (fnlen==18 && strncmp(fn,"_ltng_from_double",18)==0) ||
                                      (fnlen==15 && strncmp(fn,"_ltng_from_int",15)==0) ||
                                      (fnlen==9 && strncmp(fn,"_ltng_ad",9)==0) ||
                                      (fnlen==12 && strncmp(fn,"_LTNG_FMOD_D",12)==0) ||
                                      (fnlen==11 && strncmp(fn,"_LTNG_DIV_D",11)==0)))
                                    lc = 1;
                            }
                        }
                        q = right; while (*q==' '||*q=='\t') q++;
                        if (*q=='_'||isalpha((unsigned char)*q)) {
                            const char *fn = q;
                            while (*q && (isalnum((unsigned char)*q)||*q=='_')) q++;
                            int fnlen = (int)(q - fn);
                            while (*q==' '||*q=='\t') q++;
                            if (*q=='(') {
                                if (!((fnlen==4 && strncmp(fn,"atoi",4)==0) ||
                                      (fnlen==4 && strncmp(fn,"atof",4)==0) ||
                                      (fnlen==5 && strncmp(fn,"atoll",5)==0) ||
                                      (fnlen==18 && strncmp(fn,"_ltng_from_double",18)==0) ||
                                      (fnlen==15 && strncmp(fn,"_ltng_from_int",15)==0) ||
                                      (fnlen==9 && strncmp(fn,"_ltng_ad",9)==0) ||
                                      (fnlen==12 && strncmp(fn,"_LTNG_FMOD_D",12)==0) ||
                                      (fnlen==11 && strncmp(fn,"_LTNG_DIV_D",11)==0)))
                                    rc = 1;
                            }
                        }
                    }
                    if ((ln && rc) || (rn && lc)) {
                        char *lq = (char*)malloc(4096); char *rq = (char*)malloc(4096);
                        if(lq&&rq){
                        if (ln) { char *_t=_ltng_cfmt("\"%s\"", left); if(_t){free(lq); lq=_t;} } else { char *_t=ltng_strdup(left?left:""); if(_t){free(lq); lq=_t;} }
                        if (rn) { char *_t=_ltng_cfmt("\"%s\"", right); if(_t){free(rq); rq=_t;} } else { char *_t=ltng_strdup(right?right:""); if(_t){free(rq); rq=_t;} }
                        if (strcmp(ops[i], "==") == 0)
                            BUF_SET(bufp, cap, "(strcmp(%s, %s) == 0)", lq, rq);
                        else
                            BUF_SET(bufp, cap, "(strcmp(%s, %s) != 0)", lq, rq);
                        }
                        free(lq); free(rq);
                        free(left); free(right);
                        return;
                    }
                }
                BUF_SET(bufp, cap, "(%s) %s (%s)", left, ops[i], right);
            }
            free(left); free(right);
            return;
        }
    }
    /* No top-level logical/comparison op: treat as value expr */
    normalize_value_expr(bufp, cap, array_access_used, table);
    free(left); free(right);
}

void normalize_mixed_expr(char **bufp, int *cap, int array_access_used, SymbolTable *table) {
    trim_c_expr(*bufp);
    normalize_or_expr(bufp, cap, array_access_used, table);
    /* Fix: strcmp(numeric_helper, "num") / strcmp("num", numeric_helper) -> numeric compare */
    for (int pass = 0; pass < 4; pass++) {
        char *s = *bufp;
        char *p = strstr(s, "strcmp(");
        if (!p) break;
        char *a1 = p + 7;
        int d = 1, inq = 0; char qc = 0; char *comma = NULL;
        char *q = a1;
        for (; *q && d > 0; q++) {
            char c = *q;
            if (inq) { if (c == '\\' && q[1]) { q++; continue; } if (c == qc) inq = 0; continue; }
            if (c == '"' || c == '\'') { inq = 1; qc = c; continue; }
            if (c == '(') d++;
            else if (c == ')') { d--; if (d == 0) { break; } }
            else if (c == ',' && d == 1 && !comma) comma = q;
        }
        if (d != 0 || !comma) break;
        char *endparen = q;
        char *after = endparen + 1;
        while (*after == ' ' || *after == '\t') after++;
        int is_eq = 0;
        if (strncmp(after, "== 0", 4) == 0) is_eq = 1;
        else if (strncmp(after, "!= 0", 4) == 0) { /* is_ne */ }
        else break;
        char *endcmp = after + 4;
        int l1 = (int)(comma - a1);
        char *leftarg = (char*)malloc(l1 + 1); if (!leftarg) break;
        memcpy(leftarg, a1, l1); leftarg[l1] = 0;
        char *a2 = comma + 1; while (*a2 == ' ' || *a2 == '\t') a2++;
        int l2 = (int)(endparen - a2);
        char *rightarg = (char*)malloc(l2 + 1); if (!rightarg) { free(leftarg); break; }
        memcpy(rightarg, a2, l2); rightarg[l2] = 0;
        trim_c_expr(leftarg); trim_c_expr(rightarg);
        int lnumh = (strstr(leftarg,"_ltng_from_double(")||strstr(leftarg,"_ltng_from_int(")||strstr(leftarg,"_ltng_ad("));
        int rnumh = (strstr(rightarg,"_ltng_from_double(")||strstr(rightarg,"_ltng_from_int(")||strstr(rightarg,"_ltng_ad("));
        char *numside = NULL; int have = 0; char *helperside = NULL; int helper_left = 0;
        if (lnumh && rightarg[0]=='"') {
            char *qe = strchr(rightarg+1,'"'); size_t nl = qe ? (size_t)(qe - (rightarg+1)) : strlen(rightarg+1);
            numside = (char*)malloc(nl+1); if(numside){ memcpy(numside,rightarg+1,nl); numside[nl]=0; helperside=leftarg; helper_left=1; have=1; }
        } else if (rnumh && leftarg[0]=='"') {
            char *qe = strchr(leftarg+1,'"'); size_t nl = qe ? (size_t)(qe - (leftarg+1)) : strlen(leftarg+1);
            numside = (char*)malloc(nl+1); if(numside){ memcpy(numside,leftarg+1,nl); numside[nl]=0; helperside=rightarg; helper_left=0; have=1; }
        }
        if (have && numside) {
            int ok=1; char *nn=numside; if(*nn=='-'||*nn=='+') nn++; if(!*nn) ok=0; for(char*t=nn;*t;t++){ if(!isdigit((unsigned char)*t)&&*t!='.') {ok=0;break;} }
            if (ok) {
                char *h = ltng_strdup(helperside); if (!h) h = ltng_strdup("");
                trim_c_expr(h);
                int h_numeric = (strstr(h,"_ltng_strict_toint(")!=NULL || strstr(h,"_ltng_strict_tofloat(")!=NULL ||
                                 strstr(h,"_LTNG_DIV_LL(")!=NULL || strstr(h,"_LTNG_MOD_LL(")!=NULL ||
                                 strstr(h,"_LTNG_DIV_D(")!=NULL || strstr(h,"_LTNG_FMOD_D(")!=NULL);
                char *repl = helper_left
                    ? _ltng_cfmt(h_numeric ? "((double)(%s) %s (%s))" : "((double)atof(%s) %s (%s))", h, is_eq?"==":"!=", numside)
                    : _ltng_cfmt(h_numeric ? "((%s) %s (double)(%s))" : "((%s) %s (double)atof(%s))", numside, is_eq?"==":"!=", h);
                if (repl) {
                    int prefix = (int)(p - *bufp);
                    char *newbuf = _ltng_cfmt("%.*s%s%s", prefix, *bufp, repl, endcmp);
                    if (newbuf) { BUF_SET(bufp, cap, "%s", newbuf); free(newbuf); }
                    free(repl);
                }
                free(h);
                free(leftarg); free(rightarg); free(numside);
                continue;
            }
        }
        free(leftarg); free(rightarg); free(numside);
        break;
    }
}



VarType collect_expression(Lexer *lexer, SymbolTable *table,
                                  char **outp, int *out_cap,
                                  int stop_on_rparen, int stop_on_comma,
                                  int *out_sl, int *out_sc, int *out_el, int *out_ec) {
    return collect_expression_ex(lexer, table, outp, out_cap,
                                 stop_on_rparen, stop_on_comma,
                                 out_sl, out_sc, out_el, out_ec, 0);
}

VarType collect_expression_ex(Lexer *lexer, SymbolTable *table,
                                     char **outp, int *out_cap,
                                     int stop_on_rparen, int stop_on_comma,
                                     int *out_sl, int *out_sc, int *out_el, int *out_ec,
                                     int stop_on_ternary_colon) {
    char *out = *outp;
    int out_size = *out_cap;
    int pos = 0;
#define CE_SYNC() do { *outp = out; *out_cap = out_size; } while(0)
#define CE_GROW(need) do {     int _need = (need);     if (pos + _need + 1 > out_size) {         int _nc = out_size * 2;         if (_nc < pos + _need + 1) _nc = pos + _need + 1;         char *_nb = (char*)realloc(out, _nc);         if (!_nb) { CE_SYNC(); if (!type_locked && comparison_or_logical && !arithmetic_used && !arith_consumed_bool && result_type == TYPE_INT) { result_type = TYPE_BOOL; } return result_type; }         out = _nb; out_size = _nc; CE_SYNC();     } } while(0)
#define CE_SNPRINTF_ADD(...) do { \
    for(;;) { CE_GROW(256); int _sn = snprintf(out + pos, out_size - pos, __VA_ARGS__); \
        if (_sn < 0) { out[pos]=0; break; } \
        if (_sn >= out_size - pos) { CE_GROW(_sn + 1); continue; } \
        pos += _sn; break; } \
} while(0)
    VarType result_type = TYPE_INT;
    int paren_depth = 0;
    int type_locked = 0;
    int arithmetic_used = 0;
    int has_string_concat = 0;
    int has_string_mult = 0;
    int array_access_used = 0;
    int has_dynamic_numeric = 0; /* unlocked numeric/unknown operands needing runtime add semantics */
    int sl=0, sc=0, el=0, ec=0, have_span=0;
    int pending_divmod = 0; /* 1 if last emitted operator was / or % in numeric context */
    int pending_divmod_is_mod = 0;
    int pending_divmod_line = 0, pending_divmod_col = 0;
    int pending_mod_op_pos = -1; /* output position of % char for float-fmod rewrite */
    int pending_bitwise_int = 0; /* bitwise xor context: emit integer numeric operands */
    int pending_numeric_unary = 0; /* 1 if last emitted + or - was unary (numeric-only operand expected) */
    int comparison_or_logical = 0;
    int arith_consumed_bool = 0;
    int depth_content_start[64];
    int depth_in_str_concat[64]; /* 1 if this paren depth is inside an outer string-concat context */
    int depth_divmod_wrap[64];  /* 0=none,1=NZDIV_LL,2=NZMOD_LL,3=NZDIV_D,4=NZMOD_D */
    int depth_divmod_line[64], depth_divmod_col[64];
    depth_content_start[0] = 0;
    depth_in_str_concat[0] = 0;
    depth_divmod_wrap[0] = 0; depth_divmod_line[0] = 0; depth_divmod_col[0] = 0;

    while (lexer->current < lexer->count) {
        Token tok = lexer_peek(lexer);
        if (tok.type == TOKEN_NEWLINE || tok.type == TOKEN_EOF) break;
        if (tok.type == TOKEN_LBRACE) {
            /* Object literal expression: parse and emit as objh handle. */
            static int _obj_expr_ctr = 0;
            char *_tmpn = _ltng_cfmt("__expr_obj_%d", ++_obj_expr_ctr);
            char *_tmpm = mangle_name_alloc(_tmpn ? _tmpn : "__expr_obj");
            if (_tmpn) free(_tmpn);
            lexer_next(lexer); /* consume { */
            parse_object_literal(lexer, table, _tmpm, 0, 0);
            const char *_ocname = symbol_table_get_cname(table, _tmpm);
            ObjSchema *_osc = obj_lookup(_ocname ? _ocname : _tmpm);
            if (_osc) {
                CE_SNPRINTF_ADD("({ _ltng_objh *__oh=_ltng_objh_new(%d);", _osc->count);
                for (int _oi = 0; _oi < _osc->count; _oi++) {
                    char *_fv = obj_resolve_field_alloc(_ocname ? _ocname : _tmpm, _osc->fields[_oi].name);
                    if (_osc->fields[_oi].type == TYPE_OBJECT) {
                        ObjSchema *_sub = obj_lookup(_fv);
                        if (_sub) {
                            CE_SNPRINTF_ADD(" { _ltng_objh *__sh=_ltng_objh_new(%d);", _sub->count);
                            for (int _si = 0; _si < _sub->count; _si++) {
                                char *_sf = obj_resolve_field_alloc(_fv, _sub->fields[_si].name);
                                CE_SNPRINTF_ADD(" _ltng_objh_set(__sh,\"%s\",%s?%s:\"\");", _sub->fields[_si].name, _sf, _sf);
                                free(_sf);
                            }
                            CE_SNPRINTF_ADD(" char *__sb=_ltng_objh_box(__sh); _ltng_objh_set(__oh,\"%s\",__sb); }", _osc->fields[_oi].name);
                        } else {
                            CE_SNPRINTF_ADD(" _ltng_objh_set(__oh,\"%s\",%s?%s:\"\");", _osc->fields[_oi].name, _fv, _fv);
                        }
                    } else {
                        CE_SNPRINTF_ADD(" _ltng_objh_set(__oh,\"%s\",%s?%s:\"\");", _osc->fields[_oi].name, _fv, _fv);
                    }
                    free(_fv);
                }
                CE_SNPRINTF_ADD(" char *__ob=_ltng_objh_box(__oh); __ob; })");
            } else {
                CE_SNPRINTF_ADD("\"object\"");
            }
            free(_tmpm);
            if (!type_locked && !comparison_or_logical) result_type = TYPE_OBJECT;
            continue;
        }
        if (tok.type == TOKEN_RBRACE && paren_depth == 0) break;
        if ((tok.type == TOKEN_RPAREN || tok.type == TOKEN_RBRACKET) && paren_depth == 0 && stop_on_rparen) break;
        if (tok.type == TOKEN_COMMA && stop_on_comma) break;
        if (tok.type == TOKEN_COLON && paren_depth == 0 && stop_on_ternary_colon) break;
        if (tok.type == TOKEN_FROM || tok.type == TOKEN_TO || tok.type == TOKEN_STEP) break;

        tok = lexer_next(lexer);
        if (!have_span) { sl = tok.line; sc = tok.col; have_span = 1; }
        el = tok.line;
        ec = tok.col + (int)strlen(tok.value);
        if (tok.type == TOKEN_STRING) ec = tok.col + (int)strlen(tok.value) + 2;
        else if (tok.type == TOKEN_CHAR) ec = tok.col + (int)strlen(tok.value) + 2;

        switch (tok.type) {
            case TOKEN_QUESTION: {
                {
                    /* Ternary conditional: cond ? true_expr : false_expr
                       Condition is the expression collected so far at this depth. */
                    int cstart = (paren_depth >= 0 && paren_depth < 64) ? depth_content_start[paren_depth] : 0;
                    if (cstart < 0) cstart = 0;
                    if (cstart > pos) cstart = 0;
                    int clen = pos - cstart;
                    if (clen < 0) clen = 0;
                    int cond_buf_cap = clen + 1; if (cond_buf_cap < 256) cond_buf_cap = 256;
                    char *cond_buf = (char*)malloc(cond_buf_cap);
                    if (!cond_buf) { error_state_add(parser_errors, tok.line, tok.col, "Out of memory"); return TYPE_NULL; }
                    memcpy(cond_buf, out + cstart, clen);
                    cond_buf[clen] = '\0';
                    VarType cond_type = result_type;

                    /* Post-process condition (subset of collect_expression end processing) */
                    sanitize_mod_atof(cond_buf, cond_buf_cap);
                    {
                        int _has_cmp = 0, _d = 0, _in = 0; char _qc = 0;
                        for (const char *_p = cond_buf; *_p; _p++) {
                            if (_in) { if (*_p == '\\' && _p[1]) { _p++; continue; } if (*_p == _qc) _in = 0; continue; }
                            if (*_p == '"' || *_p == '\'') { _in = 1; _qc = *_p; continue; }
                            if (*_p == '(' || *_p == '{' || *_p == '[') { _d++; continue; }
                            if (*_p == ')' || *_p == '}' || *_p == ']') { if (_d > 0) _d--; continue; }
                            if (_d == 0) {
                                if ((_p[0]=='='&&_p[1]=='=') || (_p[0]=='!'&&_p[1]=='=') ||
                                    (_p[0]=='<'&&_p[1]=='=') || (_p[0]=='>'&&_p[1]=='=') ||
                                    (_p[0]=='&'&&_p[1]=='&') || (_p[0]=='|'&&_p[1]=='|')) { _has_cmp = 1; break; }
                                if (*_p == '<' || *_p == '>') { _has_cmp = 1; break; }
                            }
                        }
                        if (_has_cmp) {
                            normalize_mixed_expr(&cond_buf, &cond_buf_cap, array_access_used, table);
                            cond_type = TYPE_INT;
                        }
                    }

                    /* Wrap string/dynamic conditions for truthiness */
                    {
                        int need_truthy = 0;
                        if (cond_type == TYPE_STRING || cond_type == TYPE_CHAR || cond_type == TYPE_OBJECT || cond_type == TYPE_NULL) {
                            need_truthy = 1;
                        }
                        /* Dynamic/untyped params emitted as atof/atoll(var) or raw var need string truthiness */
                        if (!need_truthy && has_dynamic_numeric) {
                            const char *cs = cond_buf;
                            while (*cs == ' ' || *cs == '\t') cs++;
                            /* check for atof(name) or atoll(name) or plain identifier */
                            const char *inner = NULL; int inner_len = 0;
                            if (strncmp(cs, "atof(", 5) == 0) {
                                inner = cs + 5;
                            } else if (strncmp(cs, "atoll(", 6) == 0) {
                                inner = cs + 6;
                            }
                            if (inner) {
                                const char *p = inner;
                                while (isalnum((unsigned char)*p) || *p == '_') p++;
                                inner_len = (int)(p - inner);
                                if (inner_len > 0 && *p == ')' && *(p+1) == '\0') {
                                    need_truthy = 1;
                                }
                            } else {
                                /* plain identifier */
                                const char *p = cs;
                                if (isalpha((unsigned char)*p) || *p == '_') {
                                    while (isalnum((unsigned char)*p) || *p == '_') p++;
                                    if (p != cs && *p == '\0') need_truthy = 1;
                                }
                            }
                            /* extract variable name for truthy wrapping */
                            if (need_truthy) {
                                char *vname = ltng_strdup(cs ? cs : "");
                                if (strncmp(cs, "atof(", 5) == 0) {
                                    const char *p2c = cs + 5; int n = 0;
                                    while (isalnum((unsigned char)*p2c) || *p2c == '_') { vname[n++] = *p2c++; }
                                    vname[n] = '\0';
                                } else if (strncmp(cs, "atoll(", 6) == 0) {
                                    const char *p2c = cs + 6; int n = 0;
                                    while (isalnum((unsigned char)*p2c) || *p2c == '_') { vname[n++] = *p2c++; }
                                    vname[n] = '\0';
                                }
                                if (vname[0]) {
                                    BUF_SET(&cond_buf, &cond_buf_cap, "_ltng_str_truthy(%s)", vname);
                                }
                                free(vname);
                            }
                        }
                        if (need_truthy && !(has_dynamic_numeric && cond_type != TYPE_STRING && cond_type != TYPE_CHAR && cond_type != TYPE_OBJECT && cond_type != TYPE_NULL)) {
                            /* already handled above for dynamic numeric case, or handle string/char/object/null */
                        }
                        if (!need_truthy) { /* nothing */ }
                        else if (cond_type == TYPE_STRING || cond_type == TYPE_CHAR || cond_type == TYPE_OBJECT || cond_type == TYPE_NULL) {
                            char *wrapped = _ltng_cfmt("_ltng_str_truthy(%s)", cond_buf);
                            if (wrapped) { SNPRINTF_FULL(cond_buf, (int){0}, "%s", wrapped); free(wrapped); }
                        }
                    }

                    /* Collect true branch (stops at matching ':') */
                    int true_buf_cap = 256;
                    char *true_buf = (char*)malloc(true_buf_cap);
                    if (!true_buf) { free(cond_buf); error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Out of memory"); return TYPE_NULL; }
                    true_buf[0] = '\0';
                    VarType true_type = collect_expression_ex(lexer, table, &true_buf, &true_buf_cap,
                                                              1, 0,
                                                              NULL, NULL, NULL, NULL, 1);

                    /* Consume ':' separator */
                    if (lexer->current < lexer->count && lexer_peek(lexer).type == TOKEN_COLON) {
                        lexer_next(lexer);
                    } else {
                        error_state_add(parser_errors, tok.line, tok.col,
                                        "Expected ':' in ternary expression");
                    }

                    /* Collect false branch (conditional-expression, inherits stop_on_ternary_colon) */
                    int false_buf_cap = 256;
                    char *false_buf = (char*)malloc(false_buf_cap);
                    if (!false_buf) { free(cond_buf); free(true_buf); error_state_add(parser_errors, tok.line, tok.col, "Out of memory"); return TYPE_NULL; }
                    false_buf[0] = '\0';
                    VarType false_type = collect_expression_ex(lexer, table, &false_buf, &false_buf_cap,
                                                               1, stop_on_comma,
                                                               NULL, NULL, NULL, NULL, stop_on_ternary_colon);

                    /* Unwrap dynamic/untyped params emitted as atof/atoll(var) to preserve string values */
                    {
                        char *bufs[2] = {true_buf, false_buf};
                        VarType *types[2] = {&true_type, &false_type};
                        for (int bi = 0; bi < 2; bi++) {
                            const char *cs = bufs[bi]; while (*cs==' '||*cs=='\t') cs++;
                            const char *inner = NULL; int off = 0;
                            if (strncmp(cs, "atof(", 5) == 0) { inner = cs + 5; off = 5; }
                            else if (strncmp(cs, "atoll(", 6) == 0) { inner = cs + 6; off = 6; }
                            else if (strncmp(cs, "(double)atoll(", 14) == 0) { inner = cs + 14; off = 14; }
                            if (inner) {
                                const char *p2i = inner; size_t n = 0; size_t vncap = 64;
                                char *vname = (char*)malloc(vncap);
                                if (!vname) { /* skip */ }
                                while (vname && (isalnum((unsigned char)*p2i) || *p2i == '_')) { if (n+1>=vncap){vncap*=2; char *nv=(char*)realloc(vname,vncap); if(!nv){free(vname);vname=NULL;break;} vname=nv;} vname[n++] = *p2i++; }
                                if (vname) vname[n] = '\0';
                                int close_ok = 0;
                                if (off == 14) { /* (double)atoll(name) */ if (*p2i==')' && *(p2i+1)==')' && *(p2i+2)=='\0') close_ok = 1; }
                                else { if (*p2i==')' && *(p2i+1)=='\0') close_ok = 1; }
                                if (vname && n > 0 && close_ok) {
                                    char *mangled_v = mangle_name_alloc(vname);
                                    int is_dyn = 0;
                                    if (symbol_table_has(table, mangled_v) && symbol_table_is_param(table, mangled_v) &&
                                        !symbol_table_get_locked(table, mangled_v)) {
                                        VarType st = symbol_table_get(table, mangled_v);
                                        VarType pdt = effective_param_default_type(vname, st);
                                        if (pdt == st) is_dyn = 1; /* untyped default */
                                    } else if (symbol_table_has(table, vname) && symbol_table_is_param(table, vname) &&
                                               !symbol_table_get_locked(table, vname)) {
                                        VarType st = symbol_table_get(table, vname);
                                        VarType pdt = effective_param_default_type(vname, st);
                                        if (pdt == st) is_dyn = 1;
                                    }
                                    if (is_dyn) {
                                        const char *cname_v = NULL;
                                        if (symbol_table_has(table, mangled_v)) cname_v = symbol_table_get_cname(table, mangled_v);
                                        else if (symbol_table_has(table, vname)) cname_v = symbol_table_get_cname(table, vname);
                                        if (!cname_v) cname_v = mangled_v;
                                        if (bi == 0) { SNPRINTF_FULL(true_buf, (int){0}, "%s", cname_v); bufs[0]=true_buf; }
                                        else { SNPRINTF_FULL(false_buf, (int){0}, "%s", cname_v); bufs[1]=false_buf; }
                                        *types[bi] = TYPE_STRING; /* treat as dynamic/string */
                                    }
                                    free(mangled_v);
                                }
                                free(vname);
                            }
                        }
                    }

                    /* Determine result type with numeric promotion */
                    VarType res_type = TYPE_STRING;
                    if (true_type == TYPE_BOOL && false_type == TYPE_BOOL) {
                        res_type = TYPE_BOOL;
                    } else if ((true_type == TYPE_INT || true_type == TYPE_BOOL) &&
                               (false_type == TYPE_INT || false_type == TYPE_BOOL)) {
                        res_type = TYPE_INT;
                    } else if ((true_type == TYPE_INT || true_type == TYPE_FLOAT || true_type == TYPE_NUM || true_type == TYPE_BOOL) &&
                               (false_type == TYPE_INT || false_type == TYPE_FLOAT || false_type == TYPE_NUM || false_type == TYPE_BOOL)) {
                        res_type = (true_type == TYPE_NUM || false_type == TYPE_NUM) ? TYPE_NUM : TYPE_FLOAT;
                    } else if (true_type == TYPE_STRING && false_type == TYPE_STRING) {
                        res_type = TYPE_STRING;
                    } else if (true_type == TYPE_CHAR && false_type == TYPE_CHAR) {
                        res_type = TYPE_CHAR;
                    } else if ((true_type == TYPE_STRING || false_type == TYPE_STRING ||
                                true_type == TYPE_CHAR || false_type == TYPE_CHAR ||
                                true_type == TYPE_NULL || false_type == TYPE_NULL ||
                                true_type == TYPE_OBJECT || false_type == TYPE_OBJECT ||
                                true_type == TYPE_ARRAY || false_type == TYPE_ARRAY)) {
                        res_type = TYPE_STRING;
                    } else {
                        res_type = TYPE_STRING;
                    }

                    /* Build combined expression, replacing from condition start at this depth */
                    int _saved_has_string_concat = has_string_concat;
                    int _saved_has_string_mult = has_string_mult;
                    int _saved_array_access_used = array_access_used;
                    int _saved_arithmetic_used = arithmetic_used;
                    pos = cstart;
                    CE_SNPRINTF_ADD( "(%s?(%s):(%s))", cond_buf, true_buf, false_buf);
                    if (pos >= out_size) { CE_GROW(1); if (pos >= out_size) pos = out_size - 1; }
                    out[pos] = '\0';
                    free(cond_buf); free(true_buf); free(false_buf);
                    result_type = res_type;
                    type_locked = 0;
                    arithmetic_used = _saved_arithmetic_used;
                    comparison_or_logical = 0;
                    has_string_concat = _saved_has_string_concat;
                    has_string_mult = _saved_has_string_mult;
                    array_access_used = _saved_array_access_used;
                    has_dynamic_numeric = 0;
                    pending_divmod = 0; pending_mod_op_pos = -1;
                    /* If this ternary is inside an outer string-concat context, the overall
                       expression remains a string expression (ternary result will be stringified). */
                    if (_saved_has_string_concat || _saved_has_string_mult) {
                        has_string_concat = _saved_has_string_concat;
                    }
                    /* At paren_depth 0 the ternary consumed the rest of this expression level */
                    if (paren_depth == 0) {
                        if (out_sl) *out_sl = sl;
                        if (out_sc) *out_sc = sc;
                        if (out_el) *out_el = el;
                        if (out_ec) *out_ec = ec;
                        if (!type_locked && comparison_or_logical && !arithmetic_used && !arith_consumed_bool && result_type == TYPE_INT) { result_type = TYPE_BOOL; } return result_type;
                    }
                    /* Inside parens: continue so outer paren/ops are processed */
                    continue;
                }
            }
            case TOKEN_PLUS_PLUS:
            case TOKEN_MINUS_MINUS: {
                /* Pre-increment/decrement as expression: ++x or --x
                   Generates a C statement expression that converts to number,
                   increments/decrements, stores back as string, returns result. */
                int is_inc = (tok.type == TOKEN_PLUS_PLUS);
                Token name = lexer_next(lexer);
                if (name.type != TOKEN_IDENT && !token_is_name(name)) {
                    error_state_add(parser_errors, tok.line, tok.col,
                        "Expected variable name after '++' or '--'");
                    break;
                }
                if (is_ltng_reserved(name.value)) {
                    error_state_add(parser_errors, name.line, name.col,
                        "Cannot use reserved word as variable name");
                    break;
                }
                char *mangled = mangle_name_alloc(name.value);
                if (!symbol_table_has(table, mangled)) {
                    error_state_add(parser_errors, name.line, name.col,
                        "Variable not declared");
                    free(mangled);
                    break;
                }
                VarType vt = symbol_table_get(table, mangled);
                if (vt == TYPE_FLOAT || vt == TYPE_NUM) {
                    if (is_inc)
                        CE_SNPRINTF_ADD(
                            "({ double _n = (double)(atof(%s) + 1.0); snprintf(%s, sizeof(%s), \"%%g\", _n); _n; })",
                            mangled, mangled, mangled);
                    else
                        CE_SNPRINTF_ADD(
                            "({ double _n = (double)(atof(%s) - 1.0); snprintf(%s, sizeof(%s), \"%%g\", _n); _n; })",
                            mangled, mangled, mangled);
                    if (!type_locked) result_type = vt;
                } else if (vt == TYPE_BOOL) {
                    if (is_inc)
                        CE_SNPRINTF_ADD(
                            "({ long long _n = (long long)((%s[0]=='t'||%s[0]=='1'?1:0) + 1); snprintf(%s, sizeof(%s), \"%%lld\", _n); _n; })",
                            mangled, mangled, mangled, mangled);
                    else
                        CE_SNPRINTF_ADD(
                            "({ long long _n = (long long)((%s[0]=='t'||%s[0]=='1'?1:0) - 1); snprintf(%s, sizeof(%s), \"%%lld\", _n); _n; })",
                            mangled, mangled, mangled, mangled);
                    if (!type_locked) result_type = TYPE_INT;
                } else {
                    if (is_inc)
                        CE_SNPRINTF_ADD(
                            "({ long long _n = (long long)(atoll(%s) + 1); snprintf(%s, sizeof(%s), \"%%lld\", _n); _n; })",
                            mangled, mangled, mangled);
                    else
                        CE_SNPRINTF_ADD(
                            "({ long long _n = (long long)(atoll(%s) - 1); snprintf(%s, sizeof(%s), \"%%lld\", _n); _n; })",
                            mangled, mangled, mangled);
                    if (!type_locked) result_type = TYPE_INT;
                }
                free(mangled);
                break;
            }
            case TOKEN_INT_LIT:
                pending_numeric_unary = 0;
                if (pending_divmod && (strcmp(tok.value, "0") == 0)) {
                    error_state_add(parser_errors, tok.line, tok.col,
                        "Division or modulo by zero");
                }
                if (pending_divmod) {
                    int _is_fmod = ((result_type == TYPE_FLOAT || result_type == TYPE_NUM) && pending_divmod_is_mod);
                    int _mop = pending_mod_op_pos;
                    if (_is_fmod && (_mop < 0 || _mop >= pos || out[_mop] != '%')) {
                        for (int _i = pos - 1; _i >= 0; _i--) { if (out[_i] == '%') { _mop = _i; break; } }
                    }
                    if (_is_fmod && _mop >= 0 && _mop < pos && out[_mop] == '%') {
                        int _lstart = 0;
                        {
                            int _j = _mop - 1;
                            while (_j >= 0 && (out[_j] == ' ' || out[_j] == '\t')) _j--;
                            if (_j >= 0 && out[_j] == ')') {
                                int _d = 1; _j--;
                                while (_j >= 0 && _d > 0) { if (out[_j] == ')') _d++; else if (out[_j] == '(') _d--; if (_d > 0) _j--; }
                                int _k = _j - 1;
                                while (_k >= 0 && (isalnum((unsigned char)out[_k]) || out[_k] == '_')) _k--;
                                _lstart = _k + 1;
                            } else {
                                while (_j >= 0 && (isalnum((unsigned char)out[_j]) || out[_j] == '_' || out[_j] == '.')) _j--;
                                _lstart = _j + 1;
                            }
                            if (_lstart < 0) _lstart = 0;
                        }
                        int _llen = _mop - _lstart; char *_left = (char*)malloc(_llen + 1); char *_prefix = (char*)malloc(_lstart + 1);
                        if (_left && _prefix) {
                            memcpy(_left, out + _lstart, _llen); _left[_llen] = 0;
                            memcpy(_prefix, out, _lstart); _prefix[_lstart] = 0;
                            pos = 0;
                            CE_SNPRINTF_ADD("%s_LTNG_FMOD_D(%s, %s, %d, %d)", _prefix, _left, tok.value, pending_divmod_line, pending_divmod_col);
                        }
                        if (_left) free(_left);
                        if (_prefix) free(_prefix);
                        if (!type_locked && result_type != TYPE_NUM) result_type = TYPE_FLOAT;
                        has_dynamic_numeric = 0;
                    } else {
                        CE_SNPRINTF_ADD( "(%s(%s,%d,%d))",
                            ((result_type == TYPE_FLOAT || result_type == TYPE_NUM) ? (pending_divmod_is_mod?"_LTNG_NZMOD_D":"_LTNG_NZDIV_D") : (pending_divmod_is_mod?"_LTNG_NZMOD_LL":"_LTNG_NZDIV_LL")),
                            tok.value, pending_divmod_line, pending_divmod_col);
                    }
                } else {
                    CE_SNPRINTF_ADD( "%s", tok.value);
                }
                if (!type_locked && result_type == TYPE_BOOL && !comparison_or_logical) result_type = TYPE_INT;
                pending_divmod = 0; pending_mod_op_pos = -1;
                break;
            case TOKEN_FLOAT_LIT:
                if (pending_divmod && atof(tok.value) == 0.0) {
                    error_state_add(parser_errors, tok.line, tok.col,
                        "Division or modulo by zero");
                }
                if (pending_divmod) {
                    int _is_fmod = pending_divmod_is_mod;
                    if (_is_fmod && pending_mod_op_pos >= 0 && pending_mod_op_pos < pos && out[pending_mod_op_pos] == '%') {
                        int _mop = pending_mod_op_pos;
                        int _lstart = 0;
                        {
                            int _j = _mop - 1;
                            while (_j >= 0 && (out[_j] == ' ' || out[_j] == '\t')) _j--;
                            if (_j >= 0 && out[_j] == ')') {
                                int _d = 1; _j--;
                                while (_j >= 0 && _d > 0) { if (out[_j] == ')') _d++; else if (out[_j] == '(') _d--; if (_d > 0) _j--; }
                                int _k = _j - 1;
                                while (_k >= 0 && (isalnum((unsigned char)out[_k]) || out[_k] == '_')) _k--;
                                _lstart = _k + 1;
                            } else {
                                while (_j >= 0 && (isalnum((unsigned char)out[_j]) || out[_j] == '_' || out[_j] == '.')) _j--;
                                _lstart = _j + 1;
                            }
                            if (_lstart < 0) _lstart = 0;
                        }
                        int _llen = _mop - _lstart; char *_left = (char*)malloc(_llen + 1); char *_prefix = (char*)malloc(_lstart + 1);
                        if (_left && _prefix) {
                            memcpy(_left, out + _lstart, _llen); _left[_llen] = 0;
                            memcpy(_prefix, out, _lstart); _prefix[_lstart] = 0;
                            pos = 0;
                            CE_SNPRINTF_ADD("%s_LTNG_FMOD_D(%s, %s, %d, %d)", _prefix, _left, tok.value, pending_divmod_line, pending_divmod_col);
                        }
                        if (_left) free(_left);
                        if (_prefix) free(_prefix);
                        if (!type_locked && result_type != TYPE_NUM) result_type = TYPE_FLOAT;
                        has_dynamic_numeric = 0;
                    } else {
                        CE_SNPRINTF_ADD( "(%s(%s,%d,%d))",
                            pending_divmod_is_mod ? "_LTNG_NZMOD_D" : "_LTNG_NZDIV_D",
                            tok.value, pending_divmod_line, pending_divmod_col);
                    }
                } else {
                    CE_SNPRINTF_ADD( "%s", tok.value);
                }
                if (!type_locked && result_type != TYPE_NUM) result_type = TYPE_FLOAT;
                pending_divmod = 0; pending_mod_op_pos = -1;
                break;
            case TOKEN_STRING:
                if (pending_divmod || pending_numeric_unary) {
                    error_state_add(parser_errors, tok.line, tok.col,
                        pending_divmod ? "Division or modulo requires numeric operands" : "Unary numeric operator requires numeric operand");
                    pending_divmod = 0; pending_mod_op_pos = -1; pending_numeric_unary = 0;
                }
                {
                    /* Interpolated string in expression context: build at runtime */
                    int _has_interp = 0;
                    for (const char *_ip = tok.value; *_ip; _ip++) { if (_ip[0]=='\\' && _ip[1]=='{' && _ip[2]=='(') { _ip+=2; continue; } if (_ip[0]=='{' && _ip[1]=='(') { _has_interp = 1; break; } }
                    if (_has_interp) {
                        /* Build: ({ char *__is=_ltng_ds_new(""); _ltng_ds_setfmt(&__is,"fmt",args...); __is; }) */
                        char *_fmt = (char*)malloc(256); int _fmtc=256; int _fmtl=0;
                        char *_args = (char*)malloc(256); int _argsc=256; int _argsl=0;
                        if (!_fmt || !_args) { free(_fmt); free(_args); CE_SNPRINTF_ADD("\"\""); if (!type_locked) result_type = TYPE_STRING; break; }
                        _fmt[0]=0; _args[0]=0;
                        #define _IFMT_ENS(n) do { int _need=_fmtl+(n)+4; if(_need>_fmtc){ int _nc=_fmtc*2; while(_nc<_need)_nc*=2; char*_nb=(char*)realloc(_fmt,_nc); if(!_nb) goto _interp_done; _fmt=_nb; _fmtc=_nc; } } while(0)
                        #define _IARG_ENS(n) do { int _need=_argsl+(n)+4; if(_need>_argsc){ int _nc=_argsc*2; while(_nc<_need)_nc*=2; char*_nb=(char*)realloc(_args,_nc); if(!_nb) goto _interp_done; _args=_nb; _argsc=_nc; } } while(0)
                        #define _IARG_ADD(...) do { for(;;){ int _av=_argsc-_argsl; int _sn=snprintf(_args+_argsl,_av>0?_av:0,__VA_ARGS__); if(_sn<0) goto _interp_done; if(_sn>=_av){ _IARG_ENS(_sn+1); continue; } _argsl+=_sn; break; } } while(0)
                        for (const char *sp = tok.value; *sp; ) {
                            if (*sp == '\\' && sp[1] == '{' && sp[2] == '(') {
                                _IFMT_ENS(2); _fmt[_fmtl++]='{'; _fmt[_fmtl++]='('; _fmt[_fmtl]=0; sp += 3;
                            } else if (*sp == '<') {
                                sp++;
                                while (*sp && *sp != '>') {
                                    unsigned char c=(unsigned char)*sp;
                                    _IFMT_ENS(4);
                                    if (c=='\\') { _fmt[_fmtl++]='\\'; _fmt[_fmtl++]='\\'; }
                                    else if (c=='"') { _fmt[_fmtl++]='\\'; _fmt[_fmtl++]='"'; }
                                    else if (c=='\n') { _fmt[_fmtl++]='\\'; _fmt[_fmtl++]='n'; }
                                    else if (c=='\t') { _fmt[_fmtl++]='\\'; _fmt[_fmtl++]='t'; }
                                    else if (c=='%') { _fmt[_fmtl++]='%'; _fmt[_fmtl++]='%'; }
                                    else { _fmt[_fmtl++]=(char)c; }
                                    _fmt[_fmtl]=0; sp++;
                                }
                                if (*sp == '>') sp++;
                            } else if (*sp == '{' && sp[1] == '(') {
                                const char *_vstart = sp + 2;
                                const char *_end = ltng_interp_end(_vstart);
                                if (_end) {
                                    int _vlen = (int)(_end - _vstart);
                                    char *_vname = (char*)malloc((size_t)_vlen + 1);
                                    if (_vname) {
                                        memcpy(_vname, _vstart, (size_t)_vlen); _vname[_vlen]=0;
                                        {
                                            int _esz=256; char *_eo=(char*)malloc(_esz); if(_eo)_eo[0]=0;
                                            VarType _et = _eo ? parse_expression_from_string(_vname, table, &_eo, &_esz) : TYPE_INT;
                                            if (_et == TYPE_FLOAT || _et == TYPE_NUM) { _IFMT_ENS(2); _fmt[_fmtl++]='%'; _fmt[_fmtl++]='g'; _fmt[_fmtl]=0; _IARG_ADD(", (double)(%s)", _eo ? _eo : "0"); }
                                            else if (_et == TYPE_BOOL) { _IFMT_ENS(2); _fmt[_fmtl++]='%'; _fmt[_fmtl++]='s'; _fmt[_fmtl]=0; _IARG_ADD(", ((%s)?\"true\":\"false\")", _eo ? _eo : "0"); }
                                            else if (_et == TYPE_STRING || _et == TYPE_CHAR || _et == TYPE_OBJECT) { _IFMT_ENS(2); _fmt[_fmtl++]='%'; _fmt[_fmtl++]='s'; _fmt[_fmtl]=0; _IARG_ADD(", (%s)", _eo ? _eo : "\"\""); }
                                            else { _IFMT_ENS(4); _fmt[_fmtl++]='%'; _fmt[_fmtl++]='l'; _fmt[_fmtl++]='l'; _fmt[_fmtl++]='d'; _fmt[_fmtl]=0; _IARG_ADD(", (long long)(%s)", _eo ? _eo : "0"); }
                                            free(_eo);
                                        }
                                        free(_vname);
                                    }
                                    sp = _end + 2;
                                } else { sp++; }
                            } else if (*sp == '%') {
                                _IFMT_ENS(2); _fmt[_fmtl++]='%'; _fmt[_fmtl++]='%'; _fmt[_fmtl]=0; sp++;
                            } else {
                                unsigned char c=(unsigned char)*sp;
                                _IFMT_ENS(4);
                                if (c=='\\') { _fmt[_fmtl++]='\\'; _fmt[_fmtl++]='\\'; }
                                else if (c=='"') { _fmt[_fmtl++]='\\'; _fmt[_fmtl++]='"'; }
                                else if (c=='\n') { _fmt[_fmtl++]='\\'; _fmt[_fmtl++]='n'; }
                                else if (c=='\t') { _fmt[_fmtl++]='\\'; _fmt[_fmtl++]='t'; }
                                else { _fmt[_fmtl++]=(char)c; }
                                _fmt[_fmtl]=0; sp++;
                            }
                        }
                        _interp_done:
                        CE_SNPRINTF_ADD("({ char *__is=_ltng_ds_new(\"\"); _ltng_ds_setfmt(&__is, \"%s\"%s); _ltng_arena_push(__is); })", _fmt, _args);
                        free(_fmt); free(_args);
                        #undef _IFMT_ENS
                        #undef _IARG_ENS
                        #undef _IARG_ADD
                        if (!type_locked) result_type = TYPE_STRING;
                    } else {
                        CE_GROW(1); if (1) out[pos++] = '"';
                        for (const char *sp = tok.value; *sp && pos < out_size - 2; sp++) {
                            unsigned char c = (unsigned char)*sp;
                            if (c == '\\') { out[pos++]='\\'; out[pos++]='\\'; }
                            else if (c == '"') { out[pos++]='\\'; out[pos++]='"'; }
                            else if (c == '\n') { out[pos++]='\\'; out[pos++]='n'; }
                            else if (c == '\t') { out[pos++]='\\'; out[pos++]='t'; }
                            else if (c == '\r') { out[pos++]='\\'; out[pos++]='r'; }
                            else { out[pos++] = c; }
                        }
                        CE_GROW(1); if (1) out[pos++] = '"';
                        out[pos] = '\0';
                        if (!type_locked) result_type = TYPE_STRING;
                    }
                }
                break;
            case TOKEN_CHAR:
                if (pending_divmod || pending_numeric_unary) {
                    error_state_add(parser_errors, tok.line, tok.col,
                        pending_divmod ? "Division or modulo requires numeric operands" : "Unary numeric operator requires numeric operand");
                    pending_divmod = 0; pending_mod_op_pos = -1; pending_numeric_unary = 0;
                }
                if (tok.value[0] != '\0') {
                    CE_SNPRINTF_ADD( "\"%s\"", tok.value);
                } else {
                    CE_SNPRINTF_ADD( "\"\"" );
                }
                if (!type_locked) result_type = TYPE_STRING;
                break;
            case TOKEN_IDENT: {
                pending_numeric_unary = 0;
                int saved_pos = pos;
                int _pd_save = pending_divmod, _pd_mod_save = pending_divmod_is_mod;
                int _pd_l_save = pending_divmod_line, _pd_c_save = pending_divmod_col;
                int _pd_mop_save = pending_mod_op_pos;
                pending_divmod = 0; pending_mod_op_pos = -1; /* prevent leaking into sub-parsing; restore for final operand emission if needed */
                /* Type conversion functions: toint/tofloat/tostring/tobool/tochar and aliases */
                if ((is_type_conversion(tok.value) ||
                     strcmp(tok.value, "int") == 0 || strcmp(tok.value, "float") == 0 ||
                     strcmp(tok.value, "num") == 0 ||
                     strcmp(tok.value, "string") == 0 || strcmp(tok.value, "bool") == 0 ||
                     strcmp(tok.value, "char") == 0) && lexer_peek(lexer).type == TOKEN_LPAREN) {
                    int _ck_int = (strcmp(tok.value,"toint")==0||strcmp(tok.value,"int")==0);
                    int _ck_float = (strcmp(tok.value,"tofloat")==0||strcmp(tok.value,"float")==0);
                    int _ck_num = (strcmp(tok.value,"tonum")==0||strcmp(tok.value,"num")==0);
                    int _ck_str = (strcmp(tok.value,"tostring")==0||strcmp(tok.value,"string")==0);
                    int _ck_bool = (strcmp(tok.value,"tobool")==0||strcmp(tok.value,"bool")==0);
                    int _ck_char = (strcmp(tok.value,"tochar")==0||strcmp(tok.value,"char")==0);
                    lexer_next(lexer); /* consume ( */
                    int inner_cap = 256;
                    char *inner = (char*)malloc(inner_cap);
                    if (!inner) { error_state_add(parser_errors, tok.line, tok.col, "Out of memory"); break; }
                    int ipos = 0;
                    int depth = 1;
                    while (lexer->current < lexer->count && depth > 0) {
                        Token itok = lexer_peek(lexer);
                        if (itok.type == TOKEN_LPAREN) depth++;
                        else if (itok.type == TOKEN_RPAREN) { depth--; if (depth == 0) break; }
                        else if (itok.type == TOKEN_NEWLINE || itok.type == TOKEN_EOF) break;
                        itok = lexer_next(lexer);
                        token_append_source(&inner, &ipos, &inner_cap, itok);
                    }
                    /* Trim trailing whitespace from inner */
                    while (ipos > 0 && (inner[ipos-1] == ' ' || inner[ipos-1] == '\t')) ipos--;
                    inner[ipos] = '\0';

                    if (lexer->current < lexer->count && lexer_peek(lexer).type == TOKEN_RPAREN) {
                        lexer_next(lexer); /* consume ) */
                    }

                    /* Helper: check if inner is a simple number literal */
                    int is_num_lit = 0;
                    int num_has_dot = 0;
                    if (ipos >= 1) {
                        const char *p = inner;
                        if (*p == '-' || *p == '+') p++;
                        if (*p != '\0') {
                            int has_digit = 0;
                            for (; *p; p++) {
                                if (isdigit((unsigned char)*p)) has_digit = 1;
                                else if (*p == '.') { num_has_dot = 1; }
                                else { has_digit = 0; break; }
                            }
                            if (has_digit) is_num_lit = 1;
                        }
                    }
                    (void)num_has_dot;

                    /* Helper: check if inner is a simple quoted string literal */
                    int is_simple_str_lit = 0;
                    int lit_start = 0, lit_end = 0; /* indices of content inside quotes */
                    if (ipos >= 2 && inner[0] == '"') {
                        int end_quote = -1;
                        for (int i = 1; i < ipos; i++) {
                            if (inner[i] == '\\' && i + 1 < ipos) i++;
                            else if (inner[i] == '"') { end_quote = i; break; }
                        }
                        if (end_quote == ipos - 1) { is_simple_str_lit = 1; lit_start = 1; lit_end = ipos - 1; }
                    } else if (ipos >= 4 && inner[0] == '\\' && inner[1] == '"' && inner[ipos-2] == '\\' && inner[ipos-1] == '"') {
                        /* escaped-quote literal form: \"...\" */
                        is_simple_str_lit = 1; lit_start = 2; lit_end = ipos - 2;
                    }
                    /* Interpolated string literals must be evaluated, not treated as raw literal content. */
                    if (is_simple_str_lit && strstr(inner, "{(") != NULL) is_simple_str_lit = 0;
                    /* Validate numeric string literals for toint/tofloat (and aliases) */
                    if (is_simple_str_lit && (_ck_int || _ck_float || _ck_num)) {
                        const char *sv = inner + lit_start;
                        int slen = lit_end - lit_start;
                        /* allow optional sign, digits, optional .digits */
                        int ok = 0;
                        if (slen > 0) {
                            int k = 0; if (sv[k]=='+'||sv[k]=='-') k++;
                            int digits = 0, dot = 0, valid = 1;
                            for (; k < slen; k++) {
                                if (sv[k] >= '0' && sv[k] <= '9') digits = 1;
                                else if (sv[k] == '.' && !dot) dot = 1;
                                else { valid = 0; break; }
                            }
                            if (valid && digits) ok = 1;
                        }
                        if (!ok) {
                            char *msg = _ltng_cfmt("Invalid conversion: cannot convert \"%.*s\" with %s", slen, sv, tok.value);
                            error_state_add(parser_errors, tok.line, tok.col, msg ? msg : "");
                            free(msg);
                        }
                    }

                    /* Determine arg form/type. Compile complex expressions; keep simple idents/lits raw. */
                    int inner_c_cap = 256;
                    char *inner_c = (char*)malloc(inner_c_cap); if (!inner_c) { error_state_add(parser_errors, tok.line, tok.col, "Out of memory"); break; } inner_c[0] = '\0';
                    const char *inner_expr = inner;
                    VarType inner_ctype = TYPE_STRING;
                    int inner_compiled = 0;
                    if (is_num_lit) {
                        inner_ctype = num_has_dot ? TYPE_FLOAT : TYPE_INT;
                    } else if (is_simple_str_lit) {
                        inner_ctype = TYPE_STRING;
                    } else {
                        /* Check if simple identifier (optionally with no complex ops) */
                        int simple_ident = 0;
                        {
                            const char *p = inner; while (*p==' '||*p=='\t') p++;
                            if (isalpha((unsigned char)*p) || *p=='_') {
                                const char *q = p+1;
                                while (isalnum((unsigned char)*q) || *q=='_') q++;
                                while (*q==' '||*q=='\t') q++;
                                if (*q=='\0') simple_ident = 1;
                            }
                        }
                        if (simple_ident) {
                            char *mname = mangle_name_alloc(inner);
                            if (symbol_table_has(table, mname)) {
                                inner_ctype = symbol_table_get(table, mname);
                                inner_expr = symbol_table_get_cname(table, mname);
                            } else if (is_bool_value(inner)) {
                                inner_ctype = TYPE_BOOL;
                                inner_expr = inner;
                            } else if (strcmp(inner, "null") == 0) {
                                inner_ctype = TYPE_NULL;
                                inner_expr = "\"null\"";
                            } else {
                                inner_ctype = TYPE_STRING;
                                inner_expr = inner;
                            }
                            free(mname);
                        } else {
                            /* Complex expression: compile */
                            inner_ctype = parse_expression_from_string(inner, table, &inner_c, &inner_c_cap);
                            if (inner_c[0] != '\0') { inner_expr = inner_c; inner_compiled = 1; }
                            else { inner_ctype = TYPE_STRING; }
                        }
                    }

                    /* helper: inner is a runtime C numeric value only when compiled to numeric expr */
                    int inner_is_cnum = inner_compiled && (inner_ctype == TYPE_INT || inner_ctype == TYPE_FLOAT || inner_ctype == TYPE_NUM || inner_ctype == TYPE_BOOL);
                    int inner_is_null_lit = (!inner_compiled && inner_ctype == TYPE_NULL);
                    if (_ck_int) {
                        if (inner_is_null_lit) {
                            CE_SNPRINTF_ADD( "_ltng_strict_toint(\"null\", %d, %d)", tok.line, tok.col);
                        } else if (is_simple_str_lit) {
                            int sval_cap = (lit_end-lit_start+1); if (sval_cap < 64) sval_cap = 64;
                            char *sval = (char*)malloc(sval_cap);
                            int sp=0;
                            if (sval) { for (int i=lit_start;i<lit_end && sp<sval_cap-1;i++){ if(inner[i]=='\\' && i+1<lit_end) sval[sp++]=inner[++i]; else sval[sp++]=inner[i]; } sval[sp]='\0'; }
                            sval[sp]='\0';
                            CE_SNPRINTF_ADD( "%lld", (long long)atoll(sval));
                        } else if (is_num_lit) {
                            CE_SNPRINTF_ADD( "%lld", (long long)atoll(inner));
                        } else if (is_bool_value(inner)) {
                            CE_SNPRINTF_ADD( "%d", (strcmp(inner,"true")==0||strcmp(inner,"t")==0)?1:0);
                        } else if (inner_is_cnum) {
                            CE_SNPRINTF_ADD( "(long long)(%s)", inner_expr);
                        } else {
                            CE_SNPRINTF_ADD( "_ltng_strict_toint(%s, %d, %d)", inner_expr, tok.line, tok.col);
                        }
                        if (!type_locked) {
                            if (result_type == TYPE_FLOAT || result_type == TYPE_NUM) { /* keep numeric promotion */ }
                            else result_type = TYPE_INT;
                        }
                    } else if (_ck_float) {
                        if (inner_is_null_lit) {
                            CE_SNPRINTF_ADD( "_ltng_strict_tofloat(\"null\", %d, %d)", tok.line, tok.col);
                        } else if (is_simple_str_lit) {
                            int sval_cap = (lit_end-lit_start+1); if (sval_cap < 64) sval_cap = 64;
                            char *sval = (char*)malloc(sval_cap);
                            int sp=0;
                            if (sval) { for (int i=lit_start;i<lit_end && sp<sval_cap-1;i++){ if(inner[i]=='\\' && i+1<lit_end) sval[sp++]=inner[++i]; else sval[sp++]=inner[i]; } sval[sp]='\0'; }
                            sval[sp]='\0';
                            CE_SNPRINTF_ADD( "%.17g", atof(sval));
                        } else if (is_num_lit) {
                            CE_SNPRINTF_ADD( "%.17g", atof(inner));
                        } else if (is_bool_value(inner)) {
                            CE_SNPRINTF_ADD( "%s", (strcmp(inner,"true")==0||strcmp(inner,"t")==0)?"1.0":"0.0");
                        } else if (inner_is_cnum) {
                            CE_SNPRINTF_ADD( "(double)(%s)", inner_expr);
                        } else {
                            CE_SNPRINTF_ADD( "_ltng_strict_tofloat(%s, %d, %d)", inner_expr, tok.line, tok.col);
                        }
                        if (!type_locked) result_type = TYPE_FLOAT;
                    } else if (_ck_num) {
                        if (inner_is_null_lit) {
                            CE_SNPRINTF_ADD( "_ltng_strict_tofloat(\"null\", %d, %d)", tok.line, tok.col);
                        } else if (is_simple_str_lit) {
                            int sval_cap = (lit_end-lit_start+1); if (sval_cap < 64) sval_cap = 64;
                            char *sval = (char*)malloc(sval_cap);
                            int sp=0;
                            if (sval) { for (int i=lit_start;i<lit_end && sp<sval_cap-1;i++){ if(inner[i]=='\\' && i+1<lit_end) sval[sp++]=inner[++i]; else sval[sp++]=inner[i]; } sval[sp]='\0'; }
                            CE_SNPRINTF_ADD( "%.17g", atof(sval ? sval : "0"));
                            if (sval) free(sval);
                        } else if (is_num_lit) {
                            CE_SNPRINTF_ADD( "%.17g", atof(inner));
                        } else if (is_bool_value(inner)) {
                            CE_SNPRINTF_ADD( "%s", (strcmp(inner,"true")==0||strcmp(inner,"t")==0)?"1.0":"0.0");
                        } else if (inner_is_cnum) {
                            CE_SNPRINTF_ADD( "(double)(%s)", inner_expr);
                        } else {
                            CE_SNPRINTF_ADD( "_ltng_strict_tofloat(%s, %d, %d)", inner_expr, tok.line, tok.col);
                        }
                        if (!type_locked) result_type = TYPE_NUM;
                    } else if (_ck_str) {
                        if (inner_is_null_lit) {
                            CE_SNPRINTF_ADD("\"null\"");
                        } else if (ipos == 4 && memcmp(inner, "true", 4) == 0) {
                            CE_SNPRINTF_ADD( "\"true\"");
                        } else if (ipos == 5 && memcmp(inner, "false", 5) == 0) {
                            CE_SNPRINTF_ADD( "\"false\"");
                        } else if (ipos == 1 && inner[0] == 't') {
                            CE_SNPRINTF_ADD( "\"true\"");
                        } else if (ipos == 1 && inner[0] == 'f') {
                            CE_SNPRINTF_ADD( "\"false\"");
                        } else if (is_num_lit) {
                            CE_SNPRINTF_ADD( "\"%s\"", inner);
                        } else if (inner_is_cnum && inner_ctype == TYPE_BOOL) {
                            CE_SNPRINTF_ADD( "((%s)?\"true\":\"false\")", inner_expr);
                        } else if (inner_is_cnum && inner_ctype == TYPE_INT) {
                            CE_SNPRINTF_ADD( "_ltng_from_int(_ltng_retbuf(), (long long)(%s))", inner_expr);
                        } else if (inner_is_cnum && (inner_ctype == TYPE_FLOAT || inner_ctype == TYPE_NUM)) {
                            CE_SNPRINTF_ADD( "_ltng_from_double(_ltng_retbuf(), (double)(%s))", inner_expr);
                        } else {
                            CE_SNPRINTF_ADD( "%s", inner_expr);
                        }
                        if (!type_locked) result_type = TYPE_STRING;
                    } else if (_ck_bool) {
                        if (inner_is_null_lit) {
                            CE_SNPRINTF_ADD("0");
                        } else if (ipos == 1 && inner[0] == '0') {
                            CE_SNPRINTF_ADD( "0");
                        } else if (is_num_lit) {
                            CE_SNPRINTF_ADD( "%d", (atof(inner)!=0.0)?1:0);
                        } else if (is_simple_str_lit) {
                            int bv = 1;
                            int slen = lit_end - lit_start;
                            int ss = lit_start, se = lit_end;
                            while (ss < se && (inner[ss]==' '||inner[ss]=='\t')) ss++;
                            while (se > ss && (inner[se-1]==' '||inner[se-1]=='\t')) se--;
                            slen = se - ss;
                            if (slen == 0) bv = 0;
                            else if (slen == 1 && inner[ss] == '0') bv = 0;
                            else if (slen == 1 && (inner[ss] == 'f' || inner[ss] == 'F')) bv = 0;
                            else if (slen == 5) {
                                char l5[6]; for(int i=0;i<5;i++){ char c=inner[ss+i]; l5[i]=(c>='A'&&c<='Z')?(char)(c-'A'+'a'):c; } l5[5]=0;
                                if (strcmp(l5,"false")==0) bv = 0;
                            }
                            CE_SNPRINTF_ADD( "%d", bv);
                        } else if (inner_is_cnum && inner_ctype == TYPE_BOOL) {
                            CE_SNPRINTF_ADD( "((%s)?1:0)", inner_expr);
                        } else if (inner_is_cnum) {
                            CE_SNPRINTF_ADD( "((%s)!=0?1:0)", inner_expr);
                        } else {
                            CE_SNPRINTF_ADD("(_ltng_str_truthy(%s)?1:0)", inner_expr);
                        }
                        if (!type_locked) {
                            if (arithmetic_used || comparison_or_logical) {
                                if (result_type != TYPE_FLOAT && result_type != TYPE_NUM) result_type = TYPE_INT;
                            } else {
                                result_type = TYPE_BOOL;
                            }
                        }
                    } else if (_ck_char) {
                        if (is_simple_str_lit && ipos >= 3) {
                            char ch = inner[lit_start];
                            if (ch == '\\' && lit_start + 1 < lit_end) {
                                char *esc = (char*)malloc(3); if(esc){ esc[0]=inner[lit_start]; esc[1]=inner[lit_start+1]; esc[2]=0;
                                CE_SNPRINTF_ADD( "\"%s\"", esc); free(esc); }
                            } else {
                                CE_SNPRINTF_ADD( "\"%c\"", ch);
                            }
                        } else if (is_num_lit) {
                            int iv = (int)atoll(inner);
                            if (iv >= 0 && iv <= 127 && iv != '\\' && iv != '"' && iv != '\n' && iv != '\t' && iv != '\r' && iv != '\0') {
                                CE_SNPRINTF_ADD( "\"%c\"", iv);
                            } else {
                                CE_SNPRINTF_ADD( "({ char *_tc=_ltng_ds_new(\"\"); int _cv=(int)(%d); if(_cv=='\\n') _ltng_ds_set(&_tc,\"\\n\"); else if(_cv=='\\t') _ltng_ds_set(&_tc,\"\\t\"); else if(_cv=='\\r') _ltng_ds_set(&_tc,\"\\r\"); else if(_cv=='\\\\') _ltng_ds_set(&_tc,\"\\\\\"); else if(_cv=='\\\"') _ltng_ds_set(&_tc,\"\\\"\"); else _ltng_ds_setfmt(&_tc,\"%%c\",(char)_cv); char *_r=_ltng_as(_tc); free(_tc); _r; })", iv);
                            }
                        } else if (inner_is_cnum) {
                            CE_SNPRINTF_ADD(
                                "({ char *_tc=_ltng_ds_fmt(\"%%c\",(char)(int)(%s)); char *_r=_ltng_as(_tc); free(_tc); _r; })",
                                inner_expr);
                        } else {
                            CE_SNPRINTF_ADD("_ltng_strict_tochar(%s, %d, %d)", inner_expr, tok.line, tok.col);
                        }
                        if (!type_locked) result_type = TYPE_CHAR;
                    }
                    continue;
                }
                if (is_bool_value(tok.value)) {
                    CE_SNPRINTF_ADD( "%s",
                        (strcmp(tok.value, "true") == 0 || strcmp(tok.value, "t") == 0) ? "1" : "0");
                    if (!type_locked && !arithmetic_used && !comparison_or_logical) result_type = TYPE_BOOL;
                    else if (!type_locked && (arithmetic_used || comparison_or_logical) && result_type != TYPE_FLOAT && result_type != TYPE_NUM) result_type = TYPE_INT;
                } else if (is_type_keyword(tok.value)) {
                    CE_SNPRINTF_ADD( "%s", tok.value);
                } else if (is_callable_ident(table, tok.value) && lexer_peek(lexer).type == TOKEN_LPAREN) {
                    lexer_next(lexer); /* consume ( */
                    ASTNode *call = parse_call_node(lexer, table, tok.value, tok.line, tok.col, NULL);
                    if (call->is_base_assign) {
                        error_state_add(parser_errors, tok.line, tok.col,
                            "function with 'base' parameter must be called with method syntax (receiver.method(args))");
                        skip_to_newline(lexer);
                        CE_SNPRINTF_ADD( "0");
                        break;
                    }
                    char *cexpr = (char*)malloc(256); int cexpr_cap256 = 256;
                    if (!cexpr) { error_state_add(parser_errors, tok.line, tok.col, "Out of memory"); break; }
                    cexpr[0] = 0;
                    build_call_cexpr(call, &cexpr, &cexpr_cap256, table);
                    VarType _chain_rt = TYPE_STRING; int chained_call = append_immediate_call_chains(lexer, table, &cexpr, &cexpr_cap256, &_chain_rt);
                    {
                        VarType crt = chained_call ? _chain_rt : infer_call_result_type(call);
                        if (chained_call) {
                            CE_SNPRINTF_ADD( "%s", cexpr);
                            if (!type_locked) result_type = _chain_rt;
                        } else if (crt == TYPE_INT) {
                            CE_SNPRINTF_ADD( "(double)atoll(%s)", cexpr);
                            if (!type_locked) result_type = TYPE_INT;
                        } else if (crt == TYPE_FLOAT || crt == TYPE_NUM) {
                            CE_SNPRINTF_ADD( "atof(%s)", cexpr);
                            if (!type_locked) result_type = crt;
                        } else if (crt == TYPE_BOOL) {
                            CE_SNPRINTF_ADD( "(%s[0]=='t'||%s[0]=='T'||%s[0]=='1'?1:0)", cexpr, cexpr, cexpr);
                            if (!type_locked) result_type = TYPE_BOOL;
                        } else if (crt == TYPE_CHAR) {
                            CE_SNPRINTF_ADD( "%s", cexpr);
                            if (!type_locked) result_type = TYPE_STRING;
                        } else if (crt == TYPE_ARRAY || ((crt == TYPE_STRING || crt == TYPE_NULL || crt == TYPE_VOID) && lexer_peek(lexer).type == TOKEN_LBRACKET)) {
                            /* Array-returning call or unknown/string call with array index postfix */
                            static int _cac_lit = 0; _cac_lit++;
                            char *_cac_tmpname = _ltng_cfmt("__cac%d", _cac_lit);
                            char *_cac_tmpm = mangle_name_alloc(_cac_tmpname);
                            free(_cac_tmpname);
                            symbol_table_add(table, _cac_tmpm, TYPE_ARRAY);
                            symbol_table_set_array_elem_type(table, _cac_tmpm, TYPE_NULL);
                            const char *_cac_cname = symbol_table_get_cname(table, _cac_tmpm);
                            ASTNode *_cac_letn = create_node(NODE_LET, _cac_cname, cexpr);
                            _cac_letn->var_type = TYPE_ARRAY;
                            _cac_letn->is_expr = 1;
                            _cac_letn->array_elem_count = 0; /* ah-unpack */
                            emit(_cac_letn);
                            char *_cac_ah = _ltng_cfmt("_ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap)", _cac_cname, _cac_cname, _cac_cname);
                            char *_cac_cur = _cac_ah;
                            VarType _cac_type = TYPE_ARRAY;
                            for (;;) {
                                Token _pk2 = lexer_peek(lexer);
                                if (_pk2.type == TOKEN_LBRACKET) {
                                    lexer_next(lexer);
                                    char *_idxe = (char*)malloc(256); int _idxe_cap256 = 256; if(_idxe) _idxe[0]=0;
                                    collect_expression(lexer, table, &_idxe, &_idxe_cap256, 1, 0, NULL,NULL,NULL,NULL);
                                    if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer);
                                    char *_next = _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); char *__r=_ltng_ds_new(\"\"); if(__ah){ int __i=(int)(%s); if(__i>0) __i--; else if(__i<0) __i=__ah->len+__i; if(__i>=0&&__i<__ah->len) _ltng_ds_set(&__r,_ltng_v_cstr(__ah->d[__i])); } _ltng_arena_push(__r); })", _cac_cur, _idxe);
                                    free(_idxe);
                                    if (_cac_cur != _cac_ah) free(_cac_cur);
                                    _cac_cur = _next; _cac_type = TYPE_STRING;
                                    break;
                                } else if (_pk2.type == TOKEN_DOT) {
                                    int _sd2 = lexer->current; lexer_next(lexer); Token _mn2 = lexer_next(lexer);
                                    if (token_is_name(_mn2) && strcmp(_mn2.value,"length")==0 && lexer_peek(lexer).type!=TOKEN_LPAREN) {
                                        char *_next = (_cac_cur==_cac_ah) ? _ltng_cfmt("(int)(%s__ah->len)", _cac_cname) : _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); int __l=__ah?__ah->len:0; __l; })", _cac_cur);
                                        if (_cac_cur != _cac_ah) free(_cac_cur);
                                        _cac_cur = _next; _cac_type = TYPE_INT; break;
                                    } else if (token_is_name(_mn2) && (strcmp(_mn2.value,"copy")==0||strcmp(_mn2.value,"slice")==0) && lexer_peek(lexer).type==TOKEN_LPAREN) {
                                        lexer_next(lexer); char *_se=NULL,*_ee=NULL;
                                        if (strcmp(_mn2.value,"slice")==0) { _se=(char*)malloc(256); int _se_cap256 = 256; if(_se)_se[0]=0; collect_expression(lexer,table,&_se,&_se_cap256,1,1,NULL,NULL,NULL,NULL); if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer); _ee=(char*)malloc(256); int _ee_cap256 = 256; if(_ee)_ee[0]=0; collect_expression(lexer,table,&_ee,&_ee_cap256,1,0,NULL,NULL,NULL,NULL); }
                                        if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                        static int _cac_cp=0; _cac_cp++; char *_cpn=_ltng_cfmt("__cac_cp%d",_cac_cp); char *_cpm=mangle_name_alloc(_cpn); free(_cpn);
                                        symbol_table_add(table,_cpm,TYPE_ARRAY); symbol_table_set_array_elem_type(table,_cpm,TYPE_NULL);
                                        ASTNode *_tn=create_node(strcmp(_mn2.value,"copy")==0?NODE_ARRAY_COPY:NODE_ARRAY_SLICE,_cpm,_cac_tmpm);
                                        if(strcmp(_mn2.value,"slice")==0){ char *_idx2=_ltng_cfmt("%s,%s",_se?_se:"0",_ee?_ee:"0"); free(_tn->array_index); _tn->array_index=_idx2?_idx2:ltng_strdup("0,0"); }
                                        _tn->var_type=TYPE_ARRAY; _tn->array_elem_type=TYPE_NULL; _tn->array_elem_count=-1; _tn->is_expr=1; emit(_tn);
                                        free(_se); free(_ee);
                                        if(_cac_cur!=_cac_ah) { free(_cac_cur); } free(_cac_ah);
                                        _cac_ah=_ltng_cfmt("_ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap)",_cpm,_cpm,_cpm); _cac_cur=_cac_ah; _cac_type=TYPE_ARRAY;
                                        free(_cac_tmpm); _cac_tmpm=_cpm; _cac_cname=symbol_table_get_cname(table,_cac_tmpm);
                                        continue;
                                    } else {
                                        lexer->current = _sd2; break;
                                    }
                                } else break;
                            }
                            if (_cac_type == TYPE_ARRAY && _cac_cur == _cac_ah) {
                                CE_SNPRINTF_ADD("%s", _cac_cur);
                                if (!type_locked) result_type = TYPE_ARRAY;
                            } else {
                                CE_SNPRINTF_ADD("%s", _cac_cur);
                                if (!type_locked) result_type = _cac_type;
                            }
                            if (_cac_cur != _cac_ah) free(_cac_cur);
                            free(_cac_ah);
                            free(_cac_tmpm);
                        } else if (crt == TYPE_STRING) {
                            CE_SNPRINTF_ADD( "%s", cexpr);
                            if (!type_locked) result_type = TYPE_STRING;
                        } else if (crt == TYPE_NULL || crt == TYPE_VOID || crt == TYPE_NUM) {
                            CE_SNPRINTF_ADD( "atof(%s)", cexpr);
                            if (!type_locked) result_type = TYPE_NUM;
                        } else {
                            CE_SNPRINTF_ADD( "%s", cexpr);
                            if (!type_locked) result_type = TYPE_STRING;
                        }
                    }
                    break;
                } else if (lexer_peek(lexer).type == TOKEN_LPAREN && strcmp(tok.value, "typeof") != 0) {
                    char *mangled = mangle_name_alloc(tok.value);
                    if (symbol_table_has(table, mangled) || symbol_table_has(table, tok.value)) {
                        /* dynamic indirect call through variable */
                        lexer_next(lexer); /* consume ( */
                        ASTNode *call = parse_call_node(lexer, table, tok.value, tok.line, tok.col, NULL);
                        if (call->is_base_assign) {
                            error_state_add(parser_errors, tok.line, tok.col,
                                "function with 'base' parameter must be called with method syntax (receiver.method(args))");
                            skip_to_newline(lexer);
                            CE_SNPRINTF_ADD( "0");
                            free(mangled);
                            break;
                        }
                        char *cexpr = (char*)malloc(256); int cexpr_cap256 = 256;
                        if (!cexpr) { error_state_add(parser_errors, tok.line, tok.col, "Out of memory"); free(mangled); break; }
                        cexpr[0] = 0;
                        build_call_cexpr(call, &cexpr, &cexpr_cap256, table);
                        VarType _chain_rt = TYPE_STRING; int chained_call = append_immediate_call_chains(lexer, table, &cexpr, &cexpr_cap256, &_chain_rt);
                        {
                            if (chained_call) {
                                CE_SNPRINTF_ADD( "%s", cexpr);
                                if (!type_locked) result_type = _chain_rt;
                            } else {
                            char *fr_cname2 = NULL; int fr_pc2 = -1;
                            VarType irt = TYPE_NULL;
                            if (fr_cname2 && symbol_table_get_func_ref(table, tok.value, &fr_cname2, &fr_pc2) && fr_cname2[0]) {
                                irt = infer_function_return_type(fr_cname2);
                            }
                            if (irt == TYPE_INT) {
                                CE_SNPRINTF_ADD( "(double)atoll(%s)", cexpr);
                                if (!type_locked) result_type = TYPE_INT;
                            } else if (irt == TYPE_FLOAT || irt == TYPE_NUM || irt == TYPE_VOID || irt == TYPE_NULL) {
                                /* unknown/void/float/num: in numeric context treat as numeric */
                                if (irt == TYPE_NULL && type_locked && result_type == TYPE_STRING) {
                                    CE_SNPRINTF_ADD( "%s", cexpr);
                                } else if (irt == TYPE_NULL && !type_locked && result_type == TYPE_STRING) {
                                    CE_SNPRINTF_ADD( "%s", cexpr);
                                } else {
                                    CE_SNPRINTF_ADD( "atof(%s)", cexpr);
                                    if (!type_locked) {
                                        if (irt == TYPE_NUM) result_type = TYPE_NUM;
                                        else if (irt == TYPE_FLOAT) result_type = TYPE_FLOAT;
                                        else result_type = TYPE_NUM; /* unknown/void dynamic numeric */
                                    }
                                }
                            } else if (irt == TYPE_STRING) {
                                CE_SNPRINTF_ADD( "%s", cexpr);
                                if (!type_locked) result_type = TYPE_STRING;
                            } else if (irt == TYPE_ARRAY) {
                                if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                                    lexer_next(lexer); /* [ */
                                    char *idxe = (char*)malloc(256); int idxe_cap256 = 256; if(idxe) idxe[0]=0;
                                    collect_expression(lexer, table, &idxe, &idxe_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                    if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer);
                                    CE_SNPRINTF_ADD(
                                        "({ _ltng_ah *__ah=_ltng_ah_unbox(%s); char *__r=_ltng_ds_new(\"\"); if(__ah){ int __i=(int)(%s); if(__i>0) __i--; else if(__i<0) __i=__ah->len+__i; if(__i>=0&&__i<__ah->len) _ltng_ds_set(&__r,_ltng_v_cstr(__ah->d[__i])); } _ltng_arena_push(__r); })",
                                        cexpr, idxe);
                                    free(idxe);
                                    if (!type_locked) result_type = TYPE_STRING;
                                } else {
                                    CE_SNPRINTF_ADD("%s", cexpr);
                                    if (!type_locked) result_type = TYPE_ARRAY;
                                }
                            } else {
                                CE_SNPRINTF_ADD( "atof(%s)", cexpr);
                                if (!type_locked) result_type = TYPE_NUM;
                            }
                            free(fr_cname2);
                            }
                        }
                        free(mangled);
                        break;
                    } else {
                        free(mangled);
                        goto collect_ident_var;
                    }
                } else if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                    /* JS-style object bracket property access: obj["key"] */
                    char *_ob_m = mangle_name_alloc(tok.value);
                    VarType _ob_vt = symbol_table_get(table, _ob_m);
                    const char *_ob_cname = symbol_table_get_cname(table, _ob_m);
                    if (!_ob_cname || !_ob_cname[0]) _ob_cname = _ob_m;
                    ObjSchema *_ob_sc = (_ob_vt == TYPE_OBJECT || obj_lookup(_ob_cname) || obj_lookup(_ob_m)) ? (obj_lookup(_ob_cname) ? obj_lookup(_ob_cname) : obj_lookup(_ob_m)) : NULL;
                    Token _bk1 = (lexer->current + 1 < lexer->count) ? lexer->tokens[lexer->current + 1] : lexer_peek(lexer);
                    if (_ob_vt != TYPE_ARRAY && _bk1.type == TOKEN_STRING) {
                        lexer_next(lexer); /* [ */
                        Token _k = lexer_next(lexer); /* string key */
                        if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer);
                        char *fv = obj_resolve_field_alloc(_ob_cname, _k.value);
                        VarType ftype = TYPE_STRING;
                        if (_ob_sc) {
                            for (int oi = 0; oi < _ob_sc->count; oi++) {
                                if (strcmp(_ob_sc->fields[oi].name, _k.value) == 0) { ftype = _ob_sc->fields[oi].type; break; }
                            }
                        }
                        /* chained access: .field or ["key"] while object */
                        while (ftype == TYPE_OBJECT && lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 1 < lexer->count) {
                            Token _nf2 = lexer->tokens[lexer->current + 1];
                            Token _nf3 = (lexer->current + 2 < lexer->count) ? lexer->tokens[lexer->current + 2] : _nf2;
                            if (!(_nf2.type == TOKEN_IDENT || token_is_name(_nf2))) break;
                            if (_nf3.type == TOKEN_LPAREN && is_function_name_scoped(table, _nf2.value)) break;
                            lexer_next(lexer); Token _nft = lexer_next(lexer);
                            ObjSchema *_subsc = obj_lookup(fv);
                            char *_nfv = obj_resolve_field_alloc(fv, _nft.value);
                            ftype = TYPE_STRING;
                            if (_subsc) { for (int _oi=0; _oi<_subsc->count; _oi++) { if (strcmp(_subsc->fields[_oi].name,_nft.value)==0){ ftype=_subsc->fields[_oi].type; break; } } }
                            free(fv); fv=_nfv; _ob_sc=_subsc;
                        }
                        while (ftype == TYPE_OBJECT && lexer_peek(lexer).type == TOKEN_LBRACKET && lexer->current + 1 < lexer->count && lexer->tokens[lexer->current + 1].type == TOKEN_STRING) {
                            lexer_next(lexer); /* [ */ Token _nft = lexer_next(lexer); if (lexer_peek(lexer).type==TOKEN_RBRACKET) lexer_next(lexer);
                            ObjSchema *_subsc = obj_lookup(fv);
                            char *_nfv = obj_resolve_field_alloc(fv, _nft.value);
                            ftype = TYPE_STRING;
                            if (_subsc) { for (int _oi=0; _oi<_subsc->count; _oi++) { if (strcmp(_subsc->fields[_oi].name,_nft.value)==0){ ftype=_subsc->fields[_oi].type; break; } } }
                            free(fv); fv=_nfv; _ob_sc=_subsc;
                        }
                        if (!_ob_sc) {
                            char *_cur = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _ob_cname, _k.value);
                            while (1) {
                                if (lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 1 < lexer->count) {
                                    Token _nf2 = lexer->tokens[lexer->current + 1];
                                    Token _nf3 = (lexer->current + 2 < lexer->count) ? lexer->tokens[lexer->current + 2] : _nf2;
                                    if (!(_nf2.type == TOKEN_IDENT || token_is_name(_nf2))) break;
                                    if (_nf3.type == TOKEN_LPAREN && is_function_name_scoped(table, _nf2.value)) break;
                                    lexer_next(lexer); Token _nft = lexer_next(lexer);
                                    char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                    free(_cur); _cur = _next; continue;
                                }
                                if (lexer_peek(lexer).type == TOKEN_LBRACKET && lexer->current + 2 < lexer->count &&
                                    lexer->tokens[lexer->current + 1].type == TOKEN_STRING &&
                                    lexer->tokens[lexer->current + 2].type == TOKEN_RBRACKET) {
                                    lexer_next(lexer); Token _nft = lexer_next(lexer); lexer_next(lexer);
                                    char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                    free(_cur); _cur = _next; continue;
                                }
                                break;
                            }
                            CE_SNPRINTF_ADD("%s", _cur);
                            free(_cur);
                            if (!type_locked) result_type = TYPE_NULL;
                            array_access_used = 1;
                            free(fv); free(_ob_m);
                            break;
                        }
                        if (ftype == TYPE_BOOL) {
                            CE_SNPRINTF_ADD("(%s[0]=='t'?1:0)", fv);
                            if (!type_locked) result_type = TYPE_BOOL;
                        } else if (ftype == TYPE_INT) {
                            CE_SNPRINTF_ADD("atoll(%s)", fv);
                            if (!type_locked) result_type = TYPE_INT;
                        } else if (ftype == TYPE_FLOAT || ftype == TYPE_NUM) {
                            CE_SNPRINTF_ADD("atof(%s)", fv);
                            if (!type_locked) result_type = ftype;
                        } else if (ftype == TYPE_OBJECT) {
                            CE_SNPRINTF_ADD("%s", fv);
                            if (!type_locked) result_type = TYPE_OBJECT;
                        } else {
                            CE_SNPRINTF_ADD("%s", fv);
                            if (!type_locked) result_type = TYPE_STRING;
                        }
                        free(fv); free(_ob_m);
                        break;
                    }
                    if (_ob_vt != TYPE_ARRAY && _bk1.type == TOKEN_IDENT &&
                        lexer->current + 2 < lexer->count && lexer->tokens[lexer->current + 2].type == TOKEN_RBRACKET) {
                        char *_km = mangle_name_alloc(_bk1.value);
                        VarType _kvt = symbol_table_get(table, _km);
                        int _k_is_str = (_kvt == TYPE_STRING || _kvt == TYPE_CHAR);
                        int _k_ok = _k_is_str || symbol_table_is_param(table, _km);
                        free(_km);
                        Token _aft = (lexer->current + 3 < lexer->count) ? lexer->tokens[lexer->current + 3] : (Token){TOKEN_EOF,"",0,0};
                        if (_k_ok && !(_ob_sc && (_aft.type == TOKEN_DOT || _aft.type == TOKEN_LBRACKET))) {
                            lexer_next(lexer); /* [ */
                            Token _k = lexer_next(lexer); /* key ident */
                            lexer_next(lexer); /* ] */
                            char *_km2 = mangle_name_alloc(_k.value);
                            const char *_kcn = symbol_table_get_cname(table, _km2);
                            if (!_kcn || !_kcn[0]) _kcn = _km2;
                            if (_ob_sc) {
                                CE_SNPRINTF_ADD("({ /*ltngobj:%s*/ const char *__ok=(const char*)(%s); (", _ob_cname, _kcn);
                                for(int _oi=0; _oi<_ob_sc->count; _oi++){
                                    char *_fv = obj_resolve_field_alloc(_ob_cname, _ob_sc->fields[_oi].name);
                                    char *_ek = obj_key_c_escape(_ob_sc->fields[_oi].name);
                                    CE_SNPRINTF_ADD("strcmp(__ok,\"%s\")==0 ? (%s ? %s : \"\") : ", _ek ? _ek : "", _fv, _fv);
                                    free(_fv); free(_ek);
                                }
                                CE_SNPRINTF_ADD("\"\" ); })");
                            } else if (symbol_table_is_param(table, _ob_m)) {
                                /* Ambiguous untyped param base: runtime object-vs-array dispatch */
                                char *_ksrc = ltng_trim_ws_dup(_k.value);
                                char *_kstr = ltng_kstr_for_ident_cname(_kcn);
                                char *_cur = NULL;
                                if (_ksrc && _ksrc[0] && !strstr(_ksrc, "*/")) {
                                    _cur = _ltng_cfmt("({ /*ltngobj:*/ /*ltngksrc:%s*/ const char *__okk=%s; const char *__oks=__okk?__okk:\"\"; _ltng_objh *__oh=_ltng_objh_unbox(%s); char *__ov; if(__oh){ __ov=_ltng_arena_dsnew(_ltng_objh_get(__oh,__oks)); } else { _ltng_ah *__ah=_ltng_ah_unbox(%s); long long __n=__ah?__ah->len:0; char *__ke=NULL; double __kd=strtod(__oks,&__ke); int __num=(__ke!=__oks && *__ke=='\\0' && __kd<1e15 && __kd>-1e15); long long __i=__num?(long long)__kd:0; __i=(__i>0)?(__i-1):((__i<0)?(__n+__i):-1); __ov=(__ah && __num && __i>=0 && __i<__n)?_ltng_arena_dsnew(_ltng_v_cstr(__ah->d[__i])):_ltng_arena_dsnew(\"\"); } __ov; })", _ksrc, _kstr ? _kstr : "(const char*)(\"\")", _ob_cname, _ob_cname);
                                } else {
                                    _cur = _ltng_cfmt("({ /*ltngobj:*/ const char *__okk=%s; const char *__oks=__okk?__okk:\"\"; _ltng_objh *__oh=_ltng_objh_unbox(%s); char *__ov; if(__oh){ __ov=_ltng_arena_dsnew(_ltng_objh_get(__oh,__oks)); } else { _ltng_ah *__ah=_ltng_ah_unbox(%s); long long __n=__ah?__ah->len:0; char *__ke=NULL; double __kd=strtod(__oks,&__ke); int __num=(__ke!=__oks && *__ke=='\\0' && __kd<1e15 && __kd>-1e15); long long __i=__num?(long long)__kd:0; __i=(__i>0)?(__i-1):((__i<0)?(__n+__i):-1); __ov=(__ah && __num && __i>=0 && __i<__n)?_ltng_arena_dsnew(_ltng_v_cstr(__ah->d[__i])):_ltng_arena_dsnew(\"\"); } __ov; })", _kstr ? _kstr : "(const char*)(\"\")", _ob_cname, _ob_cname);
                                }
                                while (_cur) {
                                    if (lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 1 < lexer->count) {
                                        Token _nf2 = lexer->tokens[lexer->current + 1];
                                        Token _nf3 = (lexer->current + 2 < lexer->count) ? lexer->tokens[lexer->current + 2] : _nf2;
                                        if (!(_nf2.type == TOKEN_IDENT || token_is_name(_nf2))) break;
                                        if (_nf3.type == TOKEN_LPAREN && is_function_name_scoped(table, _nf2.value)) break;
                                        lexer_next(lexer); Token _nft = lexer_next(lexer);
                                        char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                        free(_cur); _cur = _next; continue;
                                    }
                                    if (lexer_peek(lexer).type == TOKEN_LBRACKET && lexer->current + 2 < lexer->count &&
                                        lexer->tokens[lexer->current + 1].type == TOKEN_STRING &&
                                        lexer->tokens[lexer->current + 2].type == TOKEN_RBRACKET) {
                                        lexer_next(lexer); Token _nft = lexer_next(lexer); lexer_next(lexer);
                                        char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                        free(_cur); _cur = _next; continue;
                                    }
                                    break;
                                }
                                if (_cur) { CE_SNPRINTF_ADD("%s", _cur); free(_cur); }
                                free(_kstr); free(_ksrc);
                            } else {
                                char *_cur = _ltng_cfmt("_ltng_objh_field(%s, %s)", _ob_cname, _kcn);
                                while (_cur) {
                                    if (lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 1 < lexer->count) {
                                        Token _nf2 = lexer->tokens[lexer->current + 1];
                                        Token _nf3 = (lexer->current + 2 < lexer->count) ? lexer->tokens[lexer->current + 2] : _nf2;
                                        if (!(_nf2.type == TOKEN_IDENT || token_is_name(_nf2))) break;
                                        if (_nf3.type == TOKEN_LPAREN && is_function_name_scoped(table, _nf2.value)) break;
                                        lexer_next(lexer); Token _nft = lexer_next(lexer);
                                        char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                        free(_cur); _cur = _next; continue;
                                    }
                                    if (lexer_peek(lexer).type == TOKEN_LBRACKET && lexer->current + 2 < lexer->count &&
                                        lexer->tokens[lexer->current + 1].type == TOKEN_STRING &&
                                        lexer->tokens[lexer->current + 2].type == TOKEN_RBRACKET) {
                                        lexer_next(lexer); Token _nft = lexer_next(lexer); lexer_next(lexer);
                                        char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                        free(_cur); _cur = _next; continue;
                                    }
                                    break;
                                }
                                if (_cur) { CE_SNPRINTF_ADD("%s", _cur); free(_cur); }
                            }
                            free(_km2); free(_ob_m);
                            if (!type_locked) result_type = TYPE_NULL;
                            array_access_used = 1;
                            break;
                        }
                    }
                    /* 4B: general string-typed key expression for object-known targets (not TYPE_ARRAY). */
                    if (_ob_vt != TYPE_ARRAY) {
                        int _maybe_num_key = (_bk1.type == TOKEN_INT_LIT || _bk1.type == TOKEN_FLOAT_LIT);
                        if (!_maybe_num_key && _bk1.type == TOKEN_IDENT) {
                            char *_kmn = mangle_name_alloc(_bk1.value);
                            if (!symbol_table_is_param(table, _kmn)) {
                                VarType _kvtn = symbol_table_get(table, _kmn);
                                if (_kvtn == TYPE_INT || _kvtn == TYPE_FLOAT || _kvtn == TYPE_NUM) _maybe_num_key = 1;
                            }
                            free(_kmn);
                        }
                        int _is_param_base = symbol_table_is_param(table, _ob_m);
                        int _ob_known = (!_maybe_num_key) && (_ob_sc || _ob_vt == TYPE_OBJECT || obj_lookup(_ob_cname) || obj_lookup(_ob_m) || _is_param_base);
                        if (_ob_known) {
                        Token _aft2 = (lexer->current + 3 < lexer->count) ? lexer->tokens[lexer->current + 3] : (Token){TOKEN_EOF,"",0,0};
                        /* avoid stealing schema-known simple computed-ident case with chained suffix (handled above) */
                        if (!(_ob_sc && _bk1.type == TOKEN_IDENT && lexer->current + 2 < lexer->count && lexer->tokens[lexer->current + 2].type == TOKEN_RBRACKET && (_aft2.type == TOKEN_DOT || _aft2.type == TOKEN_LBRACKET))) {
                            lexer_next(lexer); /* [ */
                            Token _kst = lexer_peek(lexer);
                            char *_kexpr = (char*)malloc(256); int _kcap=256; if(_kexpr) _kexpr[0]=0;
                            VarType _kvt2 = collect_expression(lexer, table, &_kexpr, &_kcap, 1, 0, NULL, NULL, NULL, NULL);
                            Token _k_end = lexer_peek(lexer);
                            char *_ksrc = NULL;
                            if (lexer->source && _kst.line > 0 && _k_end.line > 0) {
                                char *_ksrc_raw = ltng_src_slice(lexer->source, _kst.line, _kst.col, _k_end.line, _k_end.col);
                                _ksrc = ltng_trim_ws_dup(_ksrc_raw);
                                free(_ksrc_raw);
                            }
                            if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer);
                            int _k_is_strlike = (_kvt2 == TYPE_STRING || _kvt2 == TYPE_CHAR || _kvt2 == TYPE_NULL);
                            if (_is_param_base || _k_is_strlike) {
                                if (_ob_sc && !_is_param_base) {
                                    CE_SNPRINTF_ADD("({ /*ltngobj:%s*/ const char *__ok=(const char*)(%s); (", _ob_cname, _kexpr ? _kexpr : "\"\"");
                                    for(int _oi=0; _oi<_ob_sc->count; _oi++){
                                        char *_fv = obj_resolve_field_alloc(_ob_cname, _ob_sc->fields[_oi].name);
                                        char *_ek = obj_key_c_escape(_ob_sc->fields[_oi].name);
                                        CE_SNPRINTF_ADD("strcmp(__ok,\"%s\")==0 ? (%s ? %s : \"\") : ", _ek ? _ek : "", _fv, _fv);
                                        free(_fv); free(_ek);
                                    }
                                    CE_SNPRINTF_ADD("\"\" ); })");
                                } else if (_is_param_base) {
                                    char *_kstr = ltng_kstr_expr(_kexpr ? _kexpr : "\"\"", _kvt2);
                                    char *_cur = NULL;
                                    if (_ksrc && _ksrc[0] && !strstr(_ksrc, "*/")) {
                                        _cur = _ltng_cfmt("({ /*ltngobj:*/ /*ltngksrc:%s*/ const char *__okk=%s; const char *__oks=__okk?__okk:\"\"; _ltng_objh *__oh=_ltng_objh_unbox(%s); char *__ov; if(__oh){ __ov=_ltng_arena_dsnew(_ltng_objh_get(__oh,__oks)); } else { _ltng_ah *__ah=_ltng_ah_unbox(%s); long long __n=__ah?__ah->len:0; char *__ke=NULL; double __kd=strtod(__oks,&__ke); int __num=(__ke!=__oks && *__ke=='\\0' && __kd<1e15 && __kd>-1e15); long long __i=__num?(long long)__kd:0; __i=(__i>0)?(__i-1):((__i<0)?(__n+__i):-1); __ov=(__ah && __num && __i>=0 && __i<__n)?_ltng_arena_dsnew(_ltng_v_cstr(__ah->d[__i])):_ltng_arena_dsnew(\"\"); } __ov; })", _ksrc, _kstr ? _kstr : "(const char*)(\"\")", _ob_cname, _ob_cname);
                                    } else {
                                        _cur = _ltng_cfmt("({ /*ltngobj:*/ const char *__okk=%s; const char *__oks=__okk?__okk:\"\"; _ltng_objh *__oh=_ltng_objh_unbox(%s); char *__ov; if(__oh){ __ov=_ltng_arena_dsnew(_ltng_objh_get(__oh,__oks)); } else { _ltng_ah *__ah=_ltng_ah_unbox(%s); long long __n=__ah?__ah->len:0; char *__ke=NULL; double __kd=strtod(__oks,&__ke); int __num=(__ke!=__oks && *__ke=='\\0' && __kd<1e15 && __kd>-1e15); long long __i=__num?(long long)__kd:0; __i=(__i>0)?(__i-1):((__i<0)?(__n+__i):-1); __ov=(__ah && __num && __i>=0 && __i<__n)?_ltng_arena_dsnew(_ltng_v_cstr(__ah->d[__i])):_ltng_arena_dsnew(\"\"); } __ov; })", _kstr ? _kstr : "(const char*)(\"\")", _ob_cname, _ob_cname);
                                    }
                                    while (_cur) {
                                        if (lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 1 < lexer->count) {
                                            Token _nf2 = lexer->tokens[lexer->current + 1];
                                            Token _nf3 = (lexer->current + 2 < lexer->count) ? lexer->tokens[lexer->current + 2] : _nf2;
                                            if (!(_nf2.type == TOKEN_IDENT || token_is_name(_nf2))) break;
                                            if (_nf3.type == TOKEN_LPAREN && is_function_name_scoped(table, _nf2.value)) break;
                                            lexer_next(lexer); Token _nft = lexer_next(lexer);
                                            char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                            free(_cur); _cur = _next; continue;
                                        }
                                        if (lexer_peek(lexer).type == TOKEN_LBRACKET && lexer->current + 2 < lexer->count &&
                                            lexer->tokens[lexer->current + 1].type == TOKEN_STRING &&
                                            lexer->tokens[lexer->current + 2].type == TOKEN_RBRACKET) {
                                            lexer_next(lexer); Token _nft = lexer_next(lexer); lexer_next(lexer);
                                            char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                            free(_cur); _cur = _next; continue;
                                        }
                                        break;
                                    }
                                    if (_cur) { CE_SNPRINTF_ADD("%s", _cur); free(_cur); }
                                    free(_kstr);
                                } else {
                                    char *_cur = _ltng_cfmt("_ltng_objh_field(%s, %s)", _ob_cname, _kexpr ? _kexpr : "\"\"");
                                    while (_cur) {
                                        if (lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 1 < lexer->count) {
                                            Token _nf2 = lexer->tokens[lexer->current + 1];
                                            Token _nf3 = (lexer->current + 2 < lexer->count) ? lexer->tokens[lexer->current + 2] : _nf2;
                                            if (!(_nf2.type == TOKEN_IDENT || token_is_name(_nf2))) break;
                                            if (_nf3.type == TOKEN_LPAREN && is_function_name_scoped(table, _nf2.value)) break;
                                            lexer_next(lexer); Token _nft = lexer_next(lexer);
                                            char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                            free(_cur); _cur = _next; continue;
                                        }
                                        if (lexer_peek(lexer).type == TOKEN_LBRACKET && lexer->current + 2 < lexer->count &&
                                            lexer->tokens[lexer->current + 1].type == TOKEN_STRING &&
                                            lexer->tokens[lexer->current + 2].type == TOKEN_RBRACKET) {
                                            lexer_next(lexer); Token _nft = lexer_next(lexer); lexer_next(lexer);
                                            char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                            free(_cur); _cur = _next; continue;
                                        }
                                        break;
                                    }
                                    if (_cur) { CE_SNPRINTF_ADD("%s", _cur); free(_cur); }
                                }
                                free(_kexpr); free(_ksrc); free(_ob_m);
                                if (!type_locked) result_type = TYPE_NULL;
                                array_access_used = 1;
                                break;
                            }
                            /* Non-string key expression on object-known target: not supported as object key here. */
                            free(_kexpr); free(_ksrc); free(_ob_m);
                            error_state_add(parser_errors, _bk1.line, _bk1.col, "Object computed key must be a string expression");
                            break;
                        }
                        }
                    }
                    free(_ob_m);
                    goto collect_ident_var;
                } else if (lexer_peek(lexer).type == TOKEN_DOT) {
                    /* Check for array methods - let TYPE_ARRAY case handle
                       these as inline C expressions (with chaining support) */
                    if (lexer->current + 2 < lexer->count &&
                        (lexer->tokens[lexer->current + 1].type == TOKEN_IDENT ||
                         token_is_name(lexer->tokens[lexer->current + 1]))) {
                        const char *_am = lexer->tokens[lexer->current + 1].value;
                        if (strcmp(_am, "push") == 0 || strcmp(_am, "pop") == 0 ||
                            strcmp(_am, "insert") == 0 || strcmp(_am, "remove") == 0 ||
                            strcmp(_am, "contains") == 0 || strcmp(_am, "indexof") == 0 ||
                            strcmp(_am, "sort") == 0 || strcmp(_am, "reverse") == 0 ||
                            strcmp(_am, "copy") == 0 || strcmp(_am, "slice") == 0) {
                            char *_am_mangled = mangle_name_alloc(tok.value);
                            int _am_is_arr = symbol_table_has(table, _am_mangled) &&
                                symbol_table_get(table, _am_mangled) == TYPE_ARRAY;
                            free(_am_mangled);
                            if (_am_is_arr) {
                                /* Don't consume - TYPE_ARRAY case handles array methods */
                                goto collect_ident_var;
                            }
                        }
                    }
                    int saved_m = lexer->current;
                    lexer_next(lexer); /* dot */
                    Token mname = lexer_next(lexer);
                    /* Array .length property (general ident context) */
                    {
                        char *tmangled = mangle_name_alloc(tok.value);
                        if (symbol_table_has(table, tmangled) &&
                            symbol_table_get(table, tmangled) == TYPE_ARRAY &&
                            strcmp(mname.value, "length") == 0 &&
                            lexer_peek(lexer).type != TOKEN_LPAREN) {
                            const char *tcname = symbol_table_get_cname(table, tmangled);
                            char *tlenname = _ltng_cfmt("%s__ah->len", tcname ? tcname : "");
                            CE_SNPRINTF_ADD(
                                "(int)(%s)", tlenname ? tlenname : "0");
                            free(tlenname);
                            free(tmangled);
                            result_type = TYPE_INT;
                            break;
                        }
                        free(tmangled);
                    }
                    if ((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                        lexer_peek(lexer).type == TOKEN_LPAREN &&
                        is_function_name_scoped(table, mname.value)) {
                        /* method call: receiver.method(args) => method(receiver, args) */
                        lexer_next(lexer); /* ( */
                        ASTNode *recv = make_receiver_arg(table, tok);
                        ASTNode *call = parse_call_node(lexer, table, mname.value, mname.line, mname.col, recv);
                        if (call->is_base_assign) {
                            /* Value-consumed context: keep receiver intact, use return value */
                            call->is_base_assign = 0;
                        }
                        char *cexpr = (char*)malloc(256); int cexpr_cap256 = 256;
                        if (!cexpr) { error_state_add(parser_errors, tok.line, tok.col, "Out of memory"); break; }
                        cexpr[0] = 0;
                        build_call_cexpr(call, &cexpr, &cexpr_cap256, table);
                        VarType _chain_rt = TYPE_STRING; int chained_call = append_immediate_call_chains(lexer, table, &cexpr, &cexpr_cap256, &_chain_rt);
                        {
                            VarType crt = chained_call ? _chain_rt : infer_call_result_type(call);
                            if (chained_call) {
                                CE_SNPRINTF_ADD( "%s", cexpr);
                                if (!type_locked) result_type = _chain_rt;
                            } else if (!type_locked && crt == TYPE_STRING && function_returns_string(mname.value)) {
                                CE_SNPRINTF_ADD( "%s", cexpr);
                                result_type = TYPE_STRING;
                            } else if (crt == TYPE_INT) {
                                CE_SNPRINTF_ADD( "(double)atoll(%s)", cexpr);
                                if (!type_locked) result_type = TYPE_INT;
                            } else if (crt == TYPE_FLOAT || crt == TYPE_NUM || crt == TYPE_NULL || crt == TYPE_VOID) {
                                CE_SNPRINTF_ADD( "atof(%s)", cexpr);
                                if (!type_locked) result_type = (crt == TYPE_NUM ? TYPE_NUM : TYPE_FLOAT);
                            } else if (crt == TYPE_STRING) {
                                CE_SNPRINTF_ADD( "%s", cexpr);
                                if (!type_locked) result_type = TYPE_STRING;
                            } else if (crt == TYPE_BOOL) {
                                CE_SNPRINTF_ADD( "(%s[0]=='t'||%s[0]=='T'||%s[0]=='1'?1:0)", cexpr, cexpr, cexpr);
                                if (!type_locked) result_type = TYPE_BOOL;
                            } else if (crt == TYPE_CHAR) {
                                CE_SNPRINTF_ADD( "%s", cexpr);
                                if (!type_locked) result_type = TYPE_STRING;
                            } else if (crt == TYPE_ARRAY) {
                                if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                                    lexer_next(lexer); /* [ */
                                    char *idxe = (char*)malloc(256); int idxe_cap256 = 256; if(idxe) idxe[0]=0;
                                    collect_expression(lexer, table, &idxe, &idxe_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                    if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer);
                                    CE_SNPRINTF_ADD(
                                        "({ _ltng_ah *__ah=_ltng_ah_unbox(%s); char *__r=_ltng_ds_new(\"\"); if(__ah){ int __i=(int)(%s); if(__i>0) __i--; else if(__i<0) __i=__ah->len+__i; if(__i>=0&&__i<__ah->len) _ltng_ds_set(&__r,_ltng_v_cstr(__ah->d[__i])); } _ltng_arena_push(__r); })",
                                        cexpr, idxe);
                                    free(idxe);
                                    if (!type_locked) result_type = TYPE_STRING;
                                } else {
                                    CE_SNPRINTF_ADD("%s", cexpr);
                                    if (!type_locked) result_type = TYPE_ARRAY;
                                }
                            } else {
                                CE_SNPRINTF_ADD( "atof(%s)", cexpr);
                                if (!type_locked) result_type = TYPE_NUM;
                            }
                        }
                    } else if (mname.type == TOKEN_IDENT || token_is_name(mname)) {
                        /* property access: obj.field */
                        char *mangled = mangle_name_alloc(tok.value);
                        const char *field_base = symbol_table_get_cname(table, mangled);
                        if (!field_base || !field_base[0]) field_base = mangled;
                        char *fv = obj_resolve_field_alloc(field_base, mname.value);
                        VarType ftype = TYPE_STRING;
                        ObjSchema *osc = obj_lookup(field_base);
                        if (!osc) osc = obj_lookup(mangled);
                        int _f_found = 0;
                        if (osc) {
                            for (int oi = 0; oi < osc->count; oi++) {
                                if (strcmp(osc->fields[oi].name, mname.value) == 0) { ftype = osc->fields[oi].type; _f_found = 1; break; }
                            }
                        }
                        /* nested JSON object field access: drill down x.a.b / x["a"]["b"] */
                        while (ftype == TYPE_OBJECT) {
                            if (lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 1 < lexer->count) {
                                Token _nf2 = lexer->tokens[lexer->current + 1];
                                Token _nf3 = (lexer->current + 2 < lexer->count) ? lexer->tokens[lexer->current + 2] : _nf2;
                                if (!(_nf2.type == TOKEN_IDENT || token_is_name(_nf2))) break;
                                if (_nf3.type == TOKEN_LPAREN && is_function_name_scoped(table, _nf2.value)) break;
                                lexer_next(lexer); /* consume . */
                                Token _nft = lexer_next(lexer); /* consume field */
                                ObjSchema *_subsc = obj_lookup(fv);
                                char *_nfv = obj_resolve_field_alloc(fv, _nft.value);
                                ftype = TYPE_STRING; _f_found = 0;
                                if (_subsc) {
                                    for (int _oi = 0; _oi < _subsc->count; _oi++) {
                                        if (strcmp(_subsc->fields[_oi].name, _nft.value) == 0) { ftype = _subsc->fields[_oi].type; _f_found = 1; break; }
                                    }
                                }
                                free(fv);
                                fv = _nfv;
                                osc = _subsc;
                                continue;
                            }
                            if (lexer_peek(lexer).type == TOKEN_LBRACKET && lexer->current + 2 < lexer->count &&
                                lexer->tokens[lexer->current + 1].type == TOKEN_STRING &&
                                lexer->tokens[lexer->current + 2].type == TOKEN_RBRACKET) {
                                lexer_next(lexer); /* [ */
                                Token _nft = lexer_next(lexer); /* string key */
                                lexer_next(lexer); /* ] */
                                ObjSchema *_subsc = obj_lookup(fv);
                                char *_nfv = obj_resolve_field_alloc(fv, _nft.value);
                                ftype = TYPE_STRING; _f_found = 0;
                                if (_subsc) {
                                    for (int _oi = 0; _oi < _subsc->count; _oi++) {
                                        if (strcmp(_subsc->fields[_oi].name, _nft.value) == 0) { ftype = _subsc->fields[_oi].type; _f_found = 1; break; }
                                    }
                                }
                                free(fv);
                                fv = _nfv;
                                osc = _subsc;
                                continue;
                            }
                            break;
                        }
                        int _is_catch_like = 0;
                        if (osc) {
                            int _ht=0,_hm=0,_hf=0;
                            for (int oi=0; oi<osc->count; oi++) {
                                if (strcmp(osc->fields[oi].name,"type")==0) _ht=1;
                                if (strcmp(osc->fields[oi].name,"message")==0) _hm=1;
                                if (strcmp(osc->fields[oi].name,"function")==0) _hf=1;
                            }
                            _is_catch_like = _ht && _hm && _hf;
                        }
                        if (!_f_found && _is_catch_like) {
                            CE_SNPRINTF_ADD( "_ltng_exc_extra_get(\"%s\")", mname.value);
                            if (!type_locked) result_type = TYPE_STRING;
                        } else if (!osc) {
                            /* Could be an objh handle at runtime (e.g. array of objects element) */
                            char *_cur = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", field_base, mname.value);
                            while (1) {
                                if (lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 1 < lexer->count) {
                                    Token _nf2 = lexer->tokens[lexer->current + 1];
                                    Token _nf3 = (lexer->current + 2 < lexer->count) ? lexer->tokens[lexer->current + 2] : _nf2;
                                    if (!(_nf2.type == TOKEN_IDENT || token_is_name(_nf2))) break;
                                    if (_nf3.type == TOKEN_LPAREN && is_function_name_scoped(table, _nf2.value)) break;
                                    lexer_next(lexer); /* consume . */
                                    Token _nft = lexer_next(lexer); /* consume field */
                                    char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                    free(_cur); _cur = _next;
                                    continue;
                                }
                                if (lexer_peek(lexer).type == TOKEN_LBRACKET && lexer->current + 2 < lexer->count &&
                                    lexer->tokens[lexer->current + 1].type == TOKEN_STRING &&
                                    lexer->tokens[lexer->current + 2].type == TOKEN_RBRACKET) {
                                    lexer_next(lexer); /* [ */
                                    Token _nft = lexer_next(lexer);
                                    lexer_next(lexer); /* ] */
                                    char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                    free(_cur); _cur = _next;
                                    continue;
                                }
                                break;
                            }
                            CE_SNPRINTF_ADD("%s", _cur);
                            free(_cur);
                            if (!type_locked) result_type = TYPE_NULL;
                            array_access_used = 1;
                        } else if (ftype == TYPE_BOOL) {
                            CE_SNPRINTF_ADD( "(%s[0]=='t'?1:0)", fv);
                            if (!type_locked) result_type = TYPE_BOOL;
                        } else if (ftype == TYPE_STRING) {
                            CE_SNPRINTF_ADD( "%s", fv);
                            if (!type_locked) result_type = TYPE_STRING;
                        } else if (ftype == TYPE_INT) {
                            CE_SNPRINTF_ADD( "atoll(%s)", fv);
                            if (!type_locked) result_type = TYPE_INT;
                        } else if (ftype == TYPE_FLOAT || ftype == TYPE_NUM) {
                            CE_SNPRINTF_ADD( "atof(%s)", fv);
                            if (!type_locked) result_type = ftype;
                        } else if (ftype == TYPE_OBJECT) {
                            CE_SNPRINTF_ADD("%s", fv);
                            if (!type_locked) result_type = TYPE_OBJECT;
                        } else if (ftype == TYPE_ARRAY) {
                            if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                                char *_cur = _ltng_cfmt("%s", fv);
                                while (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                                    lexer_next(lexer);
                                    char *_idxe = (char*)malloc(256); int _idxe_cap256 = 256; if(_idxe) _idxe[0]=0;
                                    collect_expression(lexer, table, &_idxe, &_idxe_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                    if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer);
                                    char *_next = _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); const char *__r=\"\"; if(__ah){ int __i=(int)(%s); if(__i>0) __i--; else if(__i<0) __i=__ah->len+__i; if(__i>=0&&__i<__ah->len) __r=_ltng_v_cstr(__ah->d[__i]); } __r; })", _cur, _idxe);
                                    free(_idxe); free(_cur); _cur = _next;
                                }
                                if (lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 2 < lexer->count) {
                                    Token _mt = lexer->tokens[lexer->current + 1];
                                    Token _mp = lexer->tokens[lexer->current + 2];
                                    int _is_m = ((_mt.type == TOKEN_IDENT || token_is_name(_mt)) && _mp.type == TOKEN_LPAREN &&
                                                 is_function_name_scoped(table, _mt.value));
                                    if (_is_m) {
                                        lexer_next(lexer); /* . */
                                        Token _mn_tok = lexer_next(lexer); /* method */
                                        lexer_next(lexer); /* ( */
                                        ASTNode *recv = create_node(NODE_PARAM, "", "");
                                        recv->is_expr = 1; recv->var_type = TYPE_STRING;
                                        { free(recv->value); recv->value = _ltng_cfmt("(%s)", _cur); }
                                        ASTNode *call = parse_call_node(lexer, table, _mn_tok.value, _mn_tok.line, _mn_tok.col, recv);
                                        if (call->is_base_assign) call->is_base_assign = 0;
                                        char *ce = (char*)malloc(256); int ce_cap = 256; if(ce) ce[0]=0;
                                        build_call_cexpr(call, &ce, &ce_cap, table);
                                        CE_SNPRINTF_ADD("%s", ce);
                                        free(ce);
                                        free(_cur);
                                        if (!type_locked) result_type = TYPE_STRING;
                                        array_access_used = 1;
                                    } else if (_mt.type == TOKEN_IDENT || token_is_name(_mt)) {
                                        lexer_next(lexer); /* . */
                                        Token _fn = lexer_next(lexer);
                                        CE_SNPRINTF_ADD("_ltng_objh_field(%s, \"%s\")", _cur, _fn.value ? _fn.value : "");
                                        free(_cur);
                                        if (!type_locked) result_type = TYPE_NULL;
                                        array_access_used = 1;
                                    } else {
                                        CE_SNPRINTF_ADD("%s", _cur);
                                        free(_cur);
                                        if (!type_locked) result_type = TYPE_STRING;
                                    }
                                } else {
                                    CE_SNPRINTF_ADD("%s", _cur);
                                    free(_cur);
                                    if (!type_locked) result_type = TYPE_STRING;
                                }
                            } else if (lexer_peek(lexer).type == TOKEN_DOT) {
                                int _sd = lexer->current; lexer_next(lexer); Token _mn = lexer_next(lexer);
                                if (token_is_name(_mn) && strcmp(_mn.value, "length") == 0 && lexer_peek(lexer).type != TOKEN_LPAREN) {
                                    CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); int __l=__ah?__ah->len:0; __l; })", fv);
                                    if (!type_locked) result_type = TYPE_INT;
                                } else if (token_is_name(_mn) && (strcmp(_mn.value,"copy")==0 || strcmp(_mn.value,"slice")==0) && lexer_peek(lexer).type == TOKEN_LPAREN) {
                                    lexer_next(lexer); /* ( */
                                    char *_se=NULL,*_ee=NULL;
                                    if (strcmp(_mn.value,"slice")==0) {
                                        _se=(char*)malloc(256); int _se_cap256 = 256; if(_se)_se[0]=0;
                                        collect_expression(lexer,table,&_se,&_se_cap256,1,1,NULL,NULL,NULL,NULL);
                                        if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                                        _ee=(char*)malloc(256); int _ee_cap256 = 256; if(_ee)_ee[0]=0;
                                        collect_expression(lexer,table,&_ee,&_ee_cap256,1,0,NULL,NULL,NULL,NULL);
                                    }
                                    if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    if (strcmp(_mn.value,"copy")==0) {
                                        CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); char *__r=_ltng_ds_new(\"\"); if(__ah){ LtngValue *__dd=NULL; int __dl=0,__dc=0; _ltng_arr_copy(__ah->d,&__dd,&__dl,&__dc,__ah->len); char *__nb=_ltng_ah_pack(__dd,__dl,__dc); _ltng_ds_set(&__r,__nb); { _ltng_ah *_eh=_ltng_ah_unbox(__r); if(_eh) _ltng_ah_retain(_eh); } _ltng_arr_free(__dd,__dl); } _ltng_arena_push(__r); })", fv);
                                    } else {
                                        CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); char *__r=_ltng_ds_new(\"\"); if(__ah){ LtngValue *__dd=NULL; int __dl=0,__dc=0; _ltng_arr_slice(__ah->d,__ah->len,(int)(%s),(int)(%s),&__dd,&__dl,&__dc); char *__nb=_ltng_ah_pack(__dd,__dl,__dc); _ltng_ds_set(&__r,__nb); { _ltng_ah *_eh=_ltng_ah_unbox(__r); if(_eh) _ltng_ah_retain(_eh); } _ltng_arr_free(__dd,__dl); } _ltng_arena_push(__r); })", fv, _se?_se:"0", _ee?_ee:"0");
                                    }
                                    free(_se); free(_ee);
                                    if (!type_locked) result_type = TYPE_ARRAY;
                                } else if (token_is_name(_mn) && (strcmp(_mn.value,"contains")==0 || strcmp(_mn.value,"indexof")==0) && lexer_peek(lexer).type == TOKEN_LPAREN) {
                                    lexer_next(lexer);
                                    char *ae=(char*)malloc(256); int ae_cap256 = 256; if(ae)ae[0]=0;
                                    VarType at=collect_expression(lexer,table,&ae,&ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                    if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    const char *fmt = (at==TYPE_INT||at==TYPE_BOOL)?"%lld":((at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s");
                                    const char *cast = (at==TYPE_INT||at==TYPE_BOOL)?"(long long)":((at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"");
                                    if (strcmp(_mn.value,"contains")==0) {
                                        if(at==TYPE_STRING||at==TYPE_NULL||at==TYPE_OBJECT||at==TYPE_ARRAY)
                                            CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); int __cr=0; if(__ah) __cr=_ltng_arr_contains(__ah->d,__ah->len,%s); __cr; })", fv, ae);
                                        else
                                            CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); int __cr=0; if(__ah){ char *__v=_ltng_ds_fmt(\"%s\",%s(%s)); __cr=_ltng_arr_contains(__ah->d,__ah->len,__v); free(__v); } __cr; })", fv, fmt, cast, ae);
                                        if (!type_locked) result_type = TYPE_BOOL;
                                    } else {
                                        if(at==TYPE_STRING||at==TYPE_NULL||at==TYPE_OBJECT||at==TYPE_ARRAY)
                                            CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); int __ir=0; if(__ah) __ir=_ltng_arr_indexof(__ah->d,__ah->len,%s); __ir; })", fv, ae);
                                        else
                                            CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); int __ir=0; if(__ah){ char *__v=_ltng_ds_fmt(\"%s\",%s(%s)); __ir=_ltng_arr_indexof(__ah->d,__ah->len,__v); free(__v); } __ir; })", fv, fmt, cast, ae);
                                        if (!type_locked) result_type = TYPE_INT;
                                    }
                                    free(ae);
                                } else if (token_is_name(_mn) && strcmp(_mn.value,"pop")==0 && lexer_peek(lexer).type == TOKEN_LPAREN) {
                                    lexer_next(lexer);
                                    char *ie=NULL;
                                    if(lexer_peek(lexer).type != TOKEN_RPAREN) { ie=(char*)malloc(256); int ie_cap256 = 256; if(ie)ie[0]=0; collect_expression(lexer,table,&ie,&ie_cap256,1,0,NULL,NULL,NULL,NULL); }
                                    if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    if (!ie) {
                                        CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); char *__r=_ltng_ds_new(\"\"); if(__ah&&__ah->len>0){ char *__pv=_ltng_arr_pop(__ah->d,&__ah->len); if(__pv){ _ltng_ds_set(&__r,__pv); } } _ltng_arena_push(__r); })", fv);
                                    } else {
                                        CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); char *__r=_ltng_ds_new(\"\"); if(__ah){ char *__pv=_ltng_arr_pop_index(__ah->d,&__ah->len,(int)(%s)); if(__pv){ _ltng_ds_set(&__r,__pv); } } _ltng_arena_push(__r); })", fv, ie);
                                    }
                                    free(ie);
                                    if (!type_locked) result_type = TYPE_STRING;
                                } else if (token_is_name(_mn) && (strcmp(_mn.value,"sort")==0||strcmp(_mn.value,"reverse")==0) && lexer_peek(lexer).type == TOKEN_LPAREN) {
                                    lexer_next(lexer); if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    if(strcmp(_mn.value,"sort")==0)
                                        CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah) _ltng_arr_sort(__ah->d,__ah->len); %s; })", fv, fv);
                                    else
                                        CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah) _ltng_arr_reverse(__ah->d,__ah->len); %s; })", fv, fv);
                                    if (!type_locked) result_type = TYPE_ARRAY;
                                } else if (token_is_name(_mn) && (strcmp(_mn.value,"push")==0||strcmp(_mn.value,"insert")==0||strcmp(_mn.value,"remove")==0) && lexer_peek(lexer).type == TOKEN_LPAREN) {
                                    lexer_next(lexer);
                                    if(strcmp(_mn.value,"push")==0) {
                                        char *ae=(char*)malloc(256); int ae_cap256 = 256; if(ae)ae[0]=0; VarType at=collect_expression(lexer,table,&ae,&ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                        if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                        if(at==TYPE_INT||at==TYPE_BOOL) CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ char *__v=_ltng_ds_fmt(\"%%lld\",(long long)(%s)); _ltng_arr_push(&__ah->d,&__ah->len,&__ah->cap,__v); free(__v); } %s; })", fv, ae, fv);
                                        else if(at==TYPE_FLOAT || at==TYPE_NUM) CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ char *__v=_ltng_ds_fmt(\"%%g\",(double)(%s)); _ltng_arr_push(&__ah->d,&__ah->len,&__ah->cap,__v); free(__v); } %s; })", fv, ae, fv);
                                        else CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ _ltng_arr_push(&__ah->d,&__ah->len,&__ah->cap,%s); } %s; })", fv, ae, fv);
                                        free(ae);
                                    } else if(strcmp(_mn.value,"insert")==0) {
                                        char *ie2=(char*)malloc(256); int ie2_cap256 = 256; char *ae=(char*)malloc(256); int ae_cap256 = 256; if(ie2)ie2[0]=0; if(ae)ae[0]=0;
                                        collect_expression(lexer,table,&ie2,&ie2_cap256,1,1,NULL,NULL,NULL,NULL);
                                        if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                                        VarType at=collect_expression(lexer,table,&ae,&ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                        if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                        if(at==TYPE_INT||at==TYPE_BOOL) CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ char *__v=_ltng_ds_fmt(\"%%lld\",(long long)(%s)); _ltng_arr_insert(&__ah->d,&__ah->len,&__ah->cap,(int)(%s),__v); free(__v); } %s; })", fv, ae, ie2, fv);
                                        else if(at==TYPE_FLOAT || at==TYPE_NUM) CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ char *__v=_ltng_ds_fmt(\"%%g\",(double)(%s)); _ltng_arr_insert(&__ah->d,&__ah->len,&__ah->cap,(int)(%s),__v); free(__v); } %s; })", fv, ae, ie2, fv);
                                        else CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ _ltng_arr_insert(&__ah->d,&__ah->len,&__ah->cap,(int)(%s),%s); } %s; })", fv, ie2, ae, fv);
                                        free(ie2); free(ae);
                                    } else {
                                        char *ie2=(char*)malloc(256); int ie2_cap256 = 256; if(ie2)ie2[0]=0; collect_expression(lexer,table,&ie2,&ie2_cap256,1,0,NULL,NULL,NULL,NULL);
                                        if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                        CE_SNPRINTF_ADD("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ _ltng_arr_remove(__ah->d,&__ah->len,(int)(%s)); } %s; })", fv, ie2, fv);
                                        free(ie2);
                                    }
                                    if (!type_locked) result_type = TYPE_ARRAY;
                                } else {
                                    lexer->current = _sd;
                                    CE_SNPRINTF_ADD("%s", fv);
                                    if (!type_locked) result_type = TYPE_ARRAY;
                                }
                            } else {
                                CE_SNPRINTF_ADD("%s", fv);
                                if (!type_locked) result_type = TYPE_ARRAY;
                            }
                        } else {
                            CE_SNPRINTF_ADD( "%s", fv);
                            if (!type_locked) result_type = TYPE_STRING;
                        }
                        free(fv);
                        free(mangled);
                    } else {
                        lexer->current = saved_m;
                        goto collect_ident_var;
                    }
                    break;
                } else if (strcmp(tok.value, "typeof") == 0) {
                    /* typeof was already consumed by lexer_next; parse typeof(arg) */
                    lexer->current--; /* unconsume typeof for try_parse_typeof */

                    Token tres = {0};
                    if (try_parse_typeof(lexer, table, &tres)) {
                        {
                            const char *_tv = tres.value ? tres.value : "";
                            if (_tv[0] == '\1' && strncmp(_tv + 1, "RT:", 3) == 0) {
                                /* runtime sentinel: emit expression directly (returns const char*) */
                                CE_SNPRINTF_ADD("%s", _tv + 4);
                            } else {
                                CE_GROW(1); out[pos++] = '"';
                                for (const char *_sp = _tv; *_sp; _sp++) {
                                    CE_GROW(2);
                                    unsigned char _c = (unsigned char)*_sp;
                                    if (_c == '\\') { out[pos++]='\\'; out[pos++]='\\'; }
                                    else if (_c == '"') { out[pos++]='\\'; out[pos++]='"'; }
                                    else if (_c == '\n') { out[pos++]='\\'; out[pos++]='n'; }
                                    else if (_c == '\t') { out[pos++]='\\'; out[pos++]='t'; }
                                    else if (_c == '\r') { out[pos++]='\\'; out[pos++]='r'; }
                                    else { out[pos++] = (char)_c; }
                                }
                                CE_GROW(1); out[pos++] = '"';
                                out[pos] = '\0';
                            }
                        }
                        if (!type_locked) result_type = TYPE_STRING;
                        continue;
                    }
                    /* try_parse_typeof restored position on failure; consume typeof and fallback */
                    lexer_next(lexer);
                    Token open = lexer_peek(lexer);
                    if (open.type != TOKEN_LPAREN) {
                        goto collect_ident_var;
                    }
                    lexer_next(lexer); /* consume ( */
                    {
                        char *_te = NULL; int _tecap = 256; _te = (char*)malloc(256); if(_te) _te[0]=0;
                        int _err_before = parser_errors ? parser_errors->count : 0;
                        int _sl=0,_sc=0,_el=0,_ec=0;
                        VarType _ety = collect_expression(lexer, table, &_te, &_tecap, 1, 0, &_sl,&_sc,&_el,&_ec);
                        (void)_ety;
                        Token _close = lexer_peek(lexer);
                        if (_close.type == TOKEN_RPAREN) {
                            lexer_next(lexer); /* consume ) */
                            if (parser_errors && parser_errors->count > _err_before) parser_errors->count = _err_before;
                            CE_SNPRINTF_ADD("_ltng_typeof_dynamic(%s)", _te ? _te : "\"\"");
                            free(_te);
                            if (!type_locked) result_type = TYPE_STRING;
                            continue;
                        }
                        if (parser_errors && parser_errors->count > _err_before) parser_errors->count = _err_before;
                        free(_te);
                    }
                    error_state_add(parser_errors, open.line, open.col,
                        "Expected ')' after typeof argument");
                    skip_to_newline(lexer);
                    CE_SNPRINTF_ADD("0");
                    continue;
                } else {
                collect_ident_var:
                    ; /* C99: declaration after label */
                    pending_divmod = _pd_save; pending_divmod_is_mod = _pd_mod_save;
                    pending_divmod_line = _pd_l_save; pending_divmod_col = _pd_c_save;
                    pending_mod_op_pos = _pd_mop_save;
                    char *mangled = mangle_name_alloc(tok.value);
                    if (!symbol_table_has(table, mangled)) {
                        if (strcmp(tok.value, "islocked") == 0 && lexer_peek(lexer).type == TOKEN_LPAREN) {
                            /* islocked(varname) -> compile-time bool */
                            lexer_next(lexer); /* ( */
                            Token arg = lexer_next(lexer);
                            if (!(arg.type == TOKEN_IDENT || token_is_name(arg))) {
                                error_state_add(parser_errors, arg.line, arg.col, "Expected variable name in islocked()");
                                skip_to_newline(lexer);
                                CE_SNPRINTF_ADD("0");
                                if (!type_locked) result_type = TYPE_BOOL;
                                free(mangled);
                                continue;
                            }
                            Token closep = lexer_next(lexer);
                            if (closep.type != TOKEN_RPAREN) {
                                error_state_add(parser_errors, closep.line, closep.col, "Expected ')' after islocked argument");
                                skip_to_newline(lexer);
                                CE_SNPRINTF_ADD("0");
                                if (!type_locked) result_type = TYPE_BOOL;
                                free(mangled);
                                continue;
                            }
                            char *rm = mangle_name_alloc(arg.value);
                            if (!symbol_table_has(table, rm)) {
                                char *errmsg = _ltng_cfmt("Variable '%s' not declared", arg.value);
                                error_state_add(parser_errors, arg.line, arg.col, errmsg ? errmsg : "");
                                free(errmsg);
                                free(rm);
                                CE_SNPRINTF_ADD("0");
                                if (!type_locked) result_type = TYPE_BOOL;
                                free(mangled);
                                continue;
                            }
                            int locked = symbol_table_get_locked(table, rm);
                            free(rm);
                            CE_SNPRINTF_ADD("%s", locked ? "1" : "0");
                            if (!type_locked) result_type = TYPE_BOOL;
                            free(mangled);
                            continue;
                        }
                        ASTNode *fndef = find_function_ast_by_name(tok.value);
                        if (fndef) {
                            if (fndef->capture_count > 0) {
                                char *_fnref = _ltng_cfmt("\"%s\"", fndef->name);
                                for (int _ci = 0; _ci < fndef->capture_count; _ci++) {
                                    char *_fnref2 = _ltng_cfmt("_ltng_add_sn(_ltng_add_sn(%s,\"\\001\"),_ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s)))", _fnref ? _fnref : "\"\"", fndef->captures[_ci]);
                                    free(_fnref); _fnref = _fnref2;
                                }
                                CE_SNPRINTF_ADD("%s", _fnref ? _fnref : "\"\"");
                                free(_fnref);
                            } else {
                                CE_SNPRINTF_ADD( "\"%s\"", fndef->name);
                            }
                            if (!type_locked) result_type = TYPE_STRING;
                        } else if (strcmp(tok.value, "null") == 0) {
                            CE_SNPRINTF_ADD("\"null\"");
                            if (!type_locked) result_type = TYPE_NULL;
                        } else {
                            char *errmsg = _ltng_cfmt("Variable '%s' not declared", tok.value);
                            error_state_add(parser_errors, tok.line, tok.col, errmsg ? errmsg : "");
                            free(errmsg);
                            CE_SNPRINTF_ADD( "0");
                        }
                    } else {
                        VarType vtype = symbol_table_get(table, mangled);
                        const char *cname = symbol_table_get_cname(table, mangled);
                        /* For parameters with a known default type, prefer that type for
                           typing/inference in expressions (and for emission of the value).
                           Untyped params with no default remain dynamic. */
                        VarType _eff_type = vtype;
                        int _has_default_type = 0;
                        if (symbol_table_is_param(table, mangled)) {
                            VarType _pdt = effective_param_default_type(tok.value, vtype);
                            if (_pdt != vtype && _pdt != TYPE_NULL) {
                                _eff_type = _pdt;
                                _has_default_type = 1;
                            }
                        }
                        VarType _emit_type = _eff_type;
                        /* in a string-building context, use the raw buffer
                           (array variables are handled by the index logic below),
                           unless the next operator requires numeric form. */
                        int _strctx_raw = (result_type == TYPE_STRING && !type_locked && _emit_type != TYPE_ARRAY);
                        if (_strctx_raw && (_emit_type == TYPE_INT || _emit_type == TYPE_FLOAT || _emit_type == TYPE_NUM || _emit_type == TYPE_BOOL)) {
                            Token _nxt = lexer_peek(lexer);
                            if (_nxt.type == TOKEN_MINUS || _nxt.type == TOKEN_SLASH || _nxt.type == TOKEN_PERCENT ||
                                _nxt.type == TOKEN_EQ_EQ || _nxt.type == TOKEN_BANG_EQ ||
                                _nxt.type == TOKEN_LT || _nxt.type == TOKEN_GT ||
                                _nxt.type == TOKEN_LT_EQ || _nxt.type == TOKEN_GT_EQ ||
                                _nxt.type == TOKEN_AMP_AMP || _nxt.type == TOKEN_PIPE_PIPE ||
                                _nxt.type == TOKEN_CARET_CARET ||
                                ((_nxt.type == TOKEN_PLUS || _nxt.type == TOKEN_STAR) && paren_depth > 0)) {
                                _strctx_raw = 0;
                            }
                        }
                        if (_strctx_raw) {
                            CE_SNPRINTF_ADD( "%s", cname);
                        } else switch (_emit_type) {
                            case TYPE_INT: {
                                char *_opnd = _ltng_cfmt("atoll(%s)", cname);
                                if (pending_divmod) {
                                    int _is_fmod = ((result_type == TYPE_FLOAT || result_type == TYPE_NUM) && pending_divmod_is_mod);
                                    if (_is_fmod && pending_mod_op_pos >= 0 && pending_mod_op_pos < pos && out[pending_mod_op_pos] == '%') {
                                        int _mop = pending_mod_op_pos;
                                        int _lstart = 0;
                                        {
                                            int _j = _mop - 1;
                                            while (_j >= 0 && (out[_j] == ' ' || out[_j] == '\t')) _j--;
                                            if (_j >= 0 && out[_j] == ')') {
                                                int _d = 1; _j--;
                                                while (_j >= 0 && _d > 0) { if (out[_j] == ')') _d++; else if (out[_j] == '(') _d--; if (_d > 0) _j--; }
                                                int _k = _j - 1;
                                                while (_k >= 0 && (isalnum((unsigned char)out[_k]) || out[_k] == '_')) _k--;
                                                _lstart = _k + 1;
                                            } else {
                                                while (_j >= 0 && (isalnum((unsigned char)out[_j]) || out[_j] == '_' || out[_j] == '.')) _j--;
                                                _lstart = _j + 1;
                                            }
                                            if (_lstart < 0) _lstart = 0;
                                        }
                                        int _llen = _mop - _lstart; char *_left = (char*)malloc(_llen + 1); char *_prefix = (char*)malloc(_lstart + 1);
                                        if (_left && _prefix) {
                                            memcpy(_left, out + _lstart, _llen); _left[_llen] = 0;
                                            memcpy(_prefix, out, _lstart); _prefix[_lstart] = 0;
                                            pos = 0;
                                            CE_SNPRINTF_ADD("%s_LTNG_FMOD_D(%s, %s, %d, %d)", _prefix, _left, _opnd, pending_divmod_line, pending_divmod_col);
                                        }
                                        if (_left) free(_left);
                                        if (_prefix) free(_prefix);
                                        has_dynamic_numeric = 0;
                                        if (!type_locked) result_type = (_emit_type == TYPE_NUM ? TYPE_NUM : TYPE_FLOAT);
                                    } else {
                                        CE_SNPRINTF_ADD( "(%s(%s,%d,%d))", ((result_type == TYPE_FLOAT || result_type == TYPE_NUM) ? (pending_divmod_is_mod?"_LTNG_NZMOD_D":"_LTNG_NZDIV_D") : (pending_divmod_is_mod?"_LTNG_NZMOD_LL":"_LTNG_NZDIV_LL")), _opnd, pending_divmod_line, pending_divmod_col);
                                    }
                                CE_GROW(4096);
                                } else CE_SNPRINTF_ADD( "%s", _opnd);
                                /* Untyped/dynamic parameters (no known default type) need runtime add semantics.
                                   Parameters with known default types are treated as typed by default. */
                                if (!_has_default_type && symbol_table_is_param(table, mangled) && !symbol_table_get_locked(table, mangled)) has_dynamic_numeric = 1;
                                free(_opnd); pending_divmod = 0; pending_mod_op_pos = -1;
                                break; }
                            case TYPE_NUM:
                            case TYPE_FLOAT: {
                                Token _nxtop = lexer_peek(lexer);
                                int _bitwise_num = (_emit_type == TYPE_NUM && (_nxtop.type == TOKEN_CARET_CARET || pending_bitwise_int));
                                if (_bitwise_num) {
                                    char *_opnd = _ltng_cfmt("atoll(%s)", cname);
                                    if (pending_divmod) {
                                        CE_SNPRINTF_ADD("(%s(%s,%d,%d))", ((result_type == TYPE_FLOAT || result_type == TYPE_NUM) ? (pending_divmod_is_mod?"_LTNG_NZMOD_D":"_LTNG_NZDIV_D") : (pending_divmod_is_mod?"_LTNG_NZMOD_LL":"_LTNG_NZDIV_LL")), _opnd, pending_divmod_line, pending_divmod_col);
                                    } else {
                                        CE_SNPRINTF_ADD("%s", _opnd);
                                    }
                                    if (!type_locked) result_type = TYPE_INT;
                                    if (!_has_default_type && symbol_table_is_param(table, mangled) && !symbol_table_get_locked(table, mangled)) has_dynamic_numeric = 1;
                                    free(_opnd); pending_divmod = 0; pending_mod_op_pos = -1;
                                    break;
                                }
                                char *_opnd = _ltng_cfmt("atof(%s)", cname);
                                if (pending_divmod) {
                                    int _is_fmod = pending_divmod_is_mod;
                                    int _mop = pending_mod_op_pos;
                                    if (_is_fmod && (_mop < 0 || _mop >= pos || out[_mop] != '%')) {
                                        for (int _i = pos - 1; _i >= 0; _i--) { if (out[_i] == '%') { _mop = _i; break; } }
                                    }
                                    if (_is_fmod && _mop >= 0 && _mop < pos && out[_mop] == '%') {
                                        int _lstart = 0;
                                        {
                                            int _j = _mop - 1;
                                            while (_j >= 0 && (out[_j] == ' ' || out[_j] == '\t')) _j--;
                                            if (_j >= 0 && out[_j] == ')') {
                                                int _d = 1; _j--;
                                                while (_j >= 0 && _d > 0) { if (out[_j] == ')') _d++; else if (out[_j] == '(') _d--; if (_d > 0) _j--; }
                                                int _k = _j - 1;
                                                while (_k >= 0 && (isalnum((unsigned char)out[_k]) || out[_k] == '_')) _k--;
                                                _lstart = _k + 1;
                                            } else {
                                                while (_j >= 0 && (isalnum((unsigned char)out[_j]) || out[_j] == '_' || out[_j] == '.')) _j--;
                                                _lstart = _j + 1;
                                            }
                                            if (_lstart < 0) _lstart = 0;
                                        }
                                        int _llen = _mop - _lstart; char *_left = (char*)malloc(_llen + 1); char *_prefix = (char*)malloc(_lstart + 1);
                                        if (_left && _prefix) {
                                            memcpy(_left, out + _lstart, _llen); _left[_llen] = 0;
                                            memcpy(_prefix, out, _lstart); _prefix[_lstart] = 0;
                                            pos = 0;
                                            CE_SNPRINTF_ADD("%s_LTNG_FMOD_D(%s, %s, %d, %d)", _prefix, _left, _opnd, pending_divmod_line, pending_divmod_col);
                                        }
                                        if (_left) free(_left);
                                        if (_prefix) free(_prefix);
                                        has_dynamic_numeric = 0;
                                        if (!type_locked && result_type != TYPE_NUM) result_type = TYPE_FLOAT;
                                    } else {
                                        CE_SNPRINTF_ADD( "(%s(%s,%d,%d))", (pending_divmod_is_mod?"_LTNG_NZMOD_D":"_LTNG_NZDIV_D"), _opnd, pending_divmod_line, pending_divmod_col);
                                    }
                                CE_GROW(4096);
                                } else CE_SNPRINTF_ADD( "%s", _opnd);
                                if (!type_locked) { if (result_type == TYPE_INT) result_type = (_emit_type == TYPE_NUM ? TYPE_NUM : TYPE_FLOAT); else if (result_type != TYPE_FLOAT && _emit_type == TYPE_NUM) result_type = TYPE_NUM; }
                                /* Untyped/dynamic parameters (no known default type) need runtime add semantics.
                                   Parameters with known default types are treated as typed by default. */
                                if (!_has_default_type && symbol_table_is_param(table, mangled) && !symbol_table_get_locked(table, mangled)) has_dynamic_numeric = 1;
                                free(_opnd); pending_divmod = 0; pending_mod_op_pos = -1;
                                break; }
                            case TYPE_CHAR:
                            case TYPE_STRING:
                            case TYPE_OBJECT:
                                CE_SNPRINTF_ADD( "%s", cname);
                                if (!type_locked) result_type = TYPE_STRING;
                                pending_divmod = 0; pending_mod_op_pos = -1;
                                break;
                            case TYPE_BOOL: {
                                char *_opnd = _ltng_cfmt("(%s[0]=='t'?1:0)", cname);
                                if (pending_divmod) {
                                    int _is_fmod = ((result_type == TYPE_FLOAT || result_type == TYPE_NUM) && pending_divmod_is_mod);
                                    if (_is_fmod && pending_mod_op_pos >= 0 && pending_mod_op_pos < pos && out[pending_mod_op_pos] == '%') {
                                        int _mop = pending_mod_op_pos;
                                        int _lstart = 0;
                                        {
                                            int _j = _mop - 1;
                                            while (_j >= 0 && (out[_j] == ' ' || out[_j] == '\t')) _j--;
                                            if (_j >= 0 && out[_j] == ')') {
                                                int _d = 1; _j--;
                                                while (_j >= 0 && _d > 0) { if (out[_j] == ')') _d++; else if (out[_j] == '(') _d--; if (_d > 0) _j--; }
                                                int _k = _j - 1;
                                                while (_k >= 0 && (isalnum((unsigned char)out[_k]) || out[_k] == '_')) _k--;
                                                _lstart = _k + 1;
                                            } else {
                                                while (_j >= 0 && (isalnum((unsigned char)out[_j]) || out[_j] == '_' || out[_j] == '.')) _j--;
                                                _lstart = _j + 1;
                                            }
                                            if (_lstart < 0) _lstart = 0;
                                        }
                                        int _llen = _mop - _lstart; char *_left = (char*)malloc(_llen + 1); char *_prefix = (char*)malloc(_lstart + 1);
                                        if (_left && _prefix) {
                                            memcpy(_left, out + _lstart, _llen); _left[_llen] = 0;
                                            memcpy(_prefix, out, _lstart); _prefix[_lstart] = 0;
                                            pos = 0;
                                            CE_SNPRINTF_ADD("%s_LTNG_FMOD_D(%s, %s, %d, %d)", _prefix, _left, _opnd, pending_divmod_line, pending_divmod_col);
                                        }
                                        if (_left) free(_left);
                                        if (_prefix) free(_prefix);
                                        has_dynamic_numeric = 0;
                                        if (!type_locked && result_type != TYPE_NUM) result_type = TYPE_FLOAT;
                                    } else {
                                        CE_SNPRINTF_ADD( "(%s(%s,%d,%d))", ((result_type == TYPE_FLOAT || result_type == TYPE_NUM) ? (pending_divmod_is_mod?"_LTNG_NZMOD_D":"_LTNG_NZDIV_D") : (pending_divmod_is_mod?"_LTNG_NZMOD_LL":"_LTNG_NZDIV_LL")), _opnd, pending_divmod_line, pending_divmod_col);
                                    }
                                CE_GROW(4096);
                                } else CE_SNPRINTF_ADD( "%s", _opnd);
                                if (!type_locked) result_type = TYPE_BOOL;
                                free(_opnd); pending_divmod = 0; pending_mod_op_pos = -1;
                                break; }
                            case TYPE_NULL:
                            default:
                                CE_SNPRINTF_ADD( "%s", cname);
                                has_dynamic_numeric = 1;
                                if (!type_locked && result_type != TYPE_STRING && result_type != TYPE_ARRAY && result_type != TYPE_OBJECT) result_type = TYPE_NUM;
                                if (!type_locked) result_type = TYPE_STRING;
                                pending_divmod = 0; pending_mod_op_pos = -1;
                                break;
                            case TYPE_ARRAY:
                                /* Check for .length property and array method calls */
                                {
                                    Token nxt = lexer_peek(lexer);
                                    if (nxt.type == TOKEN_DOT) {
                                        int saved_dot = lexer->current;
                                        lexer_next(lexer); /* consume . */
                                        Token mname = lexer_next(lexer);

                                        char *arrname = _ltng_cfmt("%s__ah->d", cname);
                                        char *lenname = _ltng_cfmt("%s__ah->len", cname);
                                        char *capname = _ltng_cfmt("%s__ah->cap", cname);

                                        /* .length property (no parens) */
                                        if ((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                                            strcmp(mname.value, "length") == 0 &&
                                            lexer_peek(lexer).type != TOKEN_LPAREN) {
                                            CE_SNPRINTF_ADD(
                                                "(int)(%s)", lenname);
                                            result_type = TYPE_INT;
                                            free(arrname); free(lenname); free(capname);
                                            if (!type_locked && comparison_or_logical && !arithmetic_used && !arith_consumed_bool && result_type == TYPE_INT) { result_type = TYPE_BOOL; } return result_type;
                                        }

                                        /* Array methods with (args) */
                                        if ((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                                            (strcmp(mname.value, "push") == 0 ||
                                             strcmp(mname.value, "pop") == 0 ||
                                             strcmp(mname.value, "insert") == 0 ||
                                             strcmp(mname.value, "remove") == 0 ||
                                             strcmp(mname.value, "contains") == 0 ||
                                             strcmp(mname.value, "indexof") == 0 ||
                                             strcmp(mname.value, "sort") == 0 ||
                                             strcmp(mname.value, "reverse") == 0)) {
                                            if (lexer_peek(lexer).type != TOKEN_LPAREN) {
                                                char *errmsg = _ltng_cfmt("Expected '(' after '%s'", mname.value);
                                                error_state_add(parser_errors, mname.line, mname.col, errmsg ? errmsg : "");
                                                free(errmsg);
                                                skip_to_newline(lexer);
                                                CE_SNPRINTF_ADD( "0");
                                                break;
                                            }
                                            /* Array method call(s) with chaining support.
                                               Value-consumed context: operate on a temp copy to keep
                                               the original receiver intact, return method result. */
                                            int _chain_prefix_cap = 16384;
                                            char *_chain_prefix = (char*)malloc(_chain_prefix_cap); if(!_chain_prefix){CE_SNPRINTF_ADD("0");free(arrname); free(lenname); free(capname); goto _arr_method_result_done;} _chain_prefix[0]=0;
                                            int _cp = 0;
                                            int _chain_step = 0;
                                            int _final_expr_cap = 4096;
                                            char *_final_expr = (char*)calloc(1,_final_expr_cap);
                                            if(!_final_expr){ CE_SNPRINTF_ADD("0"); free(arrname); free(lenname); free(capname); goto _arr_method_result_done; }
                                            int _chain_err = 0;
                                            Token _cm = mname;
                                            /* Copy original array into temp working array */
                                            EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                "LtngValue *__td=NULL; int __tl=0; int __tc=0; _ltng_arr_copy(%s, &__td, &__tl, &__tc, %s); ",
                                                arrname, lenname);
                                            const char *_wa = "__td"; /* working array data */
                                            const char *_wl = "__tl"; /* working array len */
                                            const char *_wc = "__tc"; /* working array cap */
                                            for (;;) {
                                                _chain_step++;
                                                if (strcmp(_cm.value, "length") == 0) {
                                                    BUF_SET(&_final_expr, &_final_expr_cap,"({ _ltng_retbuf_fmt(\"%%d\", (int)(%s)); })", _wl);
                                                    result_type = TYPE_STRING;
                                                    break;
                                                }
                                                if (lexer_peek(lexer).type != TOKEN_LPAREN) {
                                                    error_state_add(parser_errors, _cm.line, _cm.col, "Expected '(' after array method name");
                                                    CE_GROW(4096);
                                                    skip_to_newline(lexer); CE_SNPRINTF_ADD( "0"); _chain_err = 1; break;
                                                }
                                                lexer_next(lexer); /* consume ( */

                                                if (strcmp(_cm.value, "push") == 0) {
                                                    char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256;
                                                    if (!arg_expr) { _chain_err = 1; break; }
                                                    arg_expr[0] = 0;
                                                    VarType arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                                    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                                        error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after push argument");
                                                        CE_GROW(4096);
                                                        skip_to_newline(lexer); CE_SNPRINTF_ADD( "0"); free(arg_expr); _chain_err = 1; break;
                                                    }
                                                    lexer_next(lexer);
                                                    {
                                                        const char *_fmt = (arg_type==TYPE_INT)?"%lld":((arg_type==TYPE_FLOAT||arg_type==TYPE_NUM)?"%g":"%s");
                                                        const char *_cast = (arg_type==TYPE_INT)?"(long long)":((arg_type==TYPE_FLOAT||arg_type==TYPE_NUM)?"(double)":"");
                                                        EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                            "char *__apv%d = _ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_push(&%s,&%s,&%s,__apv%d); char *__apr%d=_ltng_retbuf_fmt(\"%%s\",__apv%d); free(__apv%d); ",
                                                            _chain_step, _fmt, _cast, arg_expr, _wa, _wl, _wc, _chain_step, _chain_step, _chain_step, _chain_step);
                                                    }
                                                    BUF_SET(&_final_expr, &_final_expr_cap, "__apr%d", _chain_step);
                                                    free(arg_expr);
                                                    result_type = TYPE_STRING;
                                                } else if (strcmp(_cm.value, "pop") == 0) {
                                                    if (lexer_peek(lexer).type == TOKEN_RPAREN) {
                                                        lexer_next(lexer);
                                                        EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                            "char *__pv%d = _ltng_arr_pop(%s, &%s); ", _chain_step, _wa, _wl);
                                                        BUF_SET(&_final_expr, &_final_expr_cap, "__pv%d", _chain_step);
                                                    } else {
                                                        char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256;
                                                        if (!idx_expr) { _chain_err = 1; break; }
                                                        idx_expr[0] = 0;
                                                        collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                                        if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                                            error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after pop index");
                                                            CE_GROW(4096);
                                                            skip_to_newline(lexer); CE_SNPRINTF_ADD( "0"); free(idx_expr); _chain_err = 1; break;
                                                        }
                                                        lexer_next(lexer);
                                                        EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                            "char *__pv%d = _ltng_arr_pop_index(%s, &%s, (int)(%s)); ",
                                                            _chain_step, _wa, _wl, idx_expr);
                                                        BUF_SET(&_final_expr, &_final_expr_cap, "__pv%d", _chain_step);
                                                        free(idx_expr);
                                                    }
                                                    result_type = TYPE_STRING;
                                                } else if (strcmp(_cm.value, "insert") == 0) {
                                                    char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256;
                                                    if (!idx_expr) { _chain_err = 1; break; }
                                                    idx_expr[0] = 0;
                                                    collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                                                    if (lexer_peek(lexer).type != TOKEN_COMMA) {
                                                        error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ',' after insert index");
                                                        CE_GROW(4096);
                                                        skip_to_newline(lexer); CE_SNPRINTF_ADD( "0"); free(idx_expr); _chain_err = 1; break;
                                                    }
                                                    lexer_next(lexer);
                                                    char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256;
                                                    if (!arg_expr) { free(idx_expr); _chain_err = 1; break; }
                                                    arg_expr[0] = 0;
                                                    VarType arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                                    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                                        error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after insert argument");
                                                        CE_GROW(4096);
                                                        skip_to_newline(lexer); CE_SNPRINTF_ADD( "0"); free(arg_expr); free(idx_expr); _chain_err = 1; break;
                                                    }
                                                    lexer_next(lexer);
                                                    {
                                                        const char *_fmt = (arg_type==TYPE_INT)?"%lld":((arg_type==TYPE_FLOAT||arg_type==TYPE_NUM)?"%g":"%s");
                                                        const char *_cast = (arg_type==TYPE_INT)?"(long long)":((arg_type==TYPE_FLOAT||arg_type==TYPE_NUM)?"(double)":"");
                                                        EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                            "char *__aiv%d = _ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_insert(&%s,&%s,&%s,(int)(%s),__aiv%d); char *__air%d=_ltng_retbuf_fmt(\"%%s\",__aiv%d); free(__aiv%d); ",
                                                            _chain_step, _fmt, _cast, arg_expr, _wa, _wl, _wc, idx_expr, _chain_step, _chain_step, _chain_step, _chain_step);
                                                    }
                                                    BUF_SET(&_final_expr, &_final_expr_cap, "__air%d", _chain_step);
                                                    free(arg_expr); free(idx_expr);
                                                    result_type = TYPE_STRING;
                                                } else if (strcmp(_cm.value, "remove") == 0) {
                                                    char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256;
                                                    if (!idx_expr) { _chain_err = 1; break; }
                                                    idx_expr[0] = 0;
                                                    collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                                    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                                        error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after remove index");
                                                        CE_GROW(4096);
                                                        skip_to_newline(lexer); CE_SNPRINTF_ADD( "0"); free(idx_expr); _chain_err = 1; break;
                                                    }
                                                    lexer_next(lexer);
                                                    EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                        "char *__rv%d = _ltng_arr_pop_index(%s, &%s, (int)(%s)); ",
                                                        _chain_step, _wa, _wl, idx_expr);
                                                    BUF_SET(&_final_expr, &_final_expr_cap, "__rv%d", _chain_step);
                                                    free(idx_expr);
                                                    result_type = TYPE_STRING;
                                                } else if (strcmp(_cm.value, "contains") == 0) {
                                                    char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256;
                                                    if (!arg_expr) { _chain_err = 1; break; }
                                                    arg_expr[0] = 0;
                                                    VarType arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                                    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                                        error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after contains argument");
                                                        CE_GROW(4096);
                                                        skip_to_newline(lexer); CE_SNPRINTF_ADD( "0"); free(arg_expr); _chain_err = 1; break;
                                                    }
                                                    lexer_next(lexer);
                                                    {
                                                        const char *_fmt = (arg_type==TYPE_INT)?"%lld":((arg_type==TYPE_FLOAT||arg_type==TYPE_NUM)?"%g":"%s");
                                                        const char *_cast = (arg_type==TYPE_INT)?"(long long)":((arg_type==TYPE_FLOAT||arg_type==TYPE_NUM)?"(double)":"");
                                                        EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                            "char *__cv%d = _ltng_ds_fmt(\"%s\",%s(%s)); int __cr%d=_ltng_arr_contains(%s,%s,__cv%d); free(__cv%d); ",
                                                            _chain_step, _fmt, _cast, arg_expr, _chain_step, _wa, _wl, _chain_step, _chain_step);
                                                    }
                                                    BUF_SET(&_final_expr, &_final_expr_cap,
                                                        "({ _ltng_retbuf_fmt(\"%%s\",__cr%d?\"true\":\"false\"); })", _chain_step);
                                                    free(arg_expr);
                                                    result_type = TYPE_STRING;
                                                } else if (strcmp(_cm.value, "indexof") == 0) {
                                                    char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256;
                                                    if (!arg_expr) { _chain_err = 1; break; }
                                                    arg_expr[0] = 0;
                                                    VarType arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                                    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                                        error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after indexof argument");
                                                        CE_GROW(4096);
                                                        skip_to_newline(lexer); CE_SNPRINTF_ADD( "0"); free(arg_expr); _chain_err = 1; break;
                                                    }
                                                    lexer_next(lexer);
                                                    {
                                                        const char *_fmt = (arg_type==TYPE_INT)?"%lld":((arg_type==TYPE_FLOAT||arg_type==TYPE_NUM)?"%g":"%s");
                                                        const char *_cast = (arg_type==TYPE_INT)?"(long long)":((arg_type==TYPE_FLOAT||arg_type==TYPE_NUM)?"(double)":"");
                                                        EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                            "char *__iv%d = _ltng_ds_fmt(\"%s\",%s(%s)); int __ir%d=_ltng_arr_indexof(%s,%s,__iv%d); free(__iv%d); ",
                                                            _chain_step, _fmt, _cast, arg_expr, _chain_step, _wa, _wl, _chain_step, _chain_step);
                                                    }
                                                    BUF_SET(&_final_expr, &_final_expr_cap,
                                                        "({ _ltng_retbuf_fmt(\"%%d\",__ir%d); })", _chain_step);
                                                    free(arg_expr);
                                                    result_type = TYPE_STRING;
                                                } else if (strcmp(_cm.value, "sort") == 0) {
                                                    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                                        error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after sort");
                                                        CE_GROW(4096);
                                                        skip_to_newline(lexer); CE_SNPRINTF_ADD( "0"); _chain_err = 1; break;
                                                    }
                                                    lexer_next(lexer);
                                                    EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                        "_ltng_arr_sort(%s, %s); ", _wa, _wl);
                                                    BUF_SET(&_final_expr, &_final_expr_cap,
                                                        "({ _ltng_retbuf_fmt(\"true\"); })");
                                                    result_type = TYPE_STRING;
                                                } else if (strcmp(_cm.value, "reverse") == 0) {
                                                    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                                        error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after reverse");
                                                        CE_GROW(4096);
                                                        skip_to_newline(lexer); CE_SNPRINTF_ADD( "0"); _chain_err = 1; break;
                                                    }
                                                    lexer_next(lexer);
                                                    EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                        "_ltng_arr_reverse(%s, %s); ", _wa, _wl);
                                                    BUF_SET(&_final_expr, &_final_expr_cap,
                                                        "({ _ltng_retbuf_fmt(\"true\"); })");
                                                    result_type = TYPE_STRING;
                                                } else {
                                                    error_state_add(parser_errors, _cm.line, _cm.col, "Unknown array method");
                                                    CE_SNPRINTF_ADD( "0");
                                                    _chain_err = 1; break;
                                                }

                                                /* Check for chained .method() on same array */
                                                if (lexer_peek(lexer).type == TOKEN_DOT) {
                                                    int saved_cdot = lexer->current;
                                                    lexer_next(lexer); /* consume . */
                                                    Token nm = lexer_peek(lexer);
                                                    if ((nm.type == TOKEN_IDENT || token_is_name(nm)) &&
                                                        (strcmp(nm.value, "push") == 0 || strcmp(nm.value, "pop") == 0 ||
                                                         strcmp(nm.value, "insert") == 0 || strcmp(nm.value, "remove") == 0 ||
                                                         strcmp(nm.value, "contains") == 0 || strcmp(nm.value, "indexof") == 0 ||
                                                         strcmp(nm.value, "sort") == 0 || strcmp(nm.value, "reverse") == 0 ||
                                                         strcmp(nm.value, "length") == 0)) {
                                                        lexer_next(lexer); /* consume method name */
                                                        _cm = nm;
                                                        continue;
                                                    }
                                                    lexer->current = saved_cdot; /* not a chainable array method */
                                                }
                                                break;
                                            }
                                            if (!_chain_err) {
                                                /* Capture final result, free temp array copy, return result */
                                                { int _fres_ap = (strstr(_final_expr, "_ltng_ah_pack(") == NULL && strstr(_final_expr, "_ltng_arena_push(") == NULL);
                                                CE_SNPRINTF_ADD(_fres_ap
                                                    ? "({ %schar *__fres = (char *)(%s); for(int _fi=0;_fi<__tl;_fi++){_ltng_arr_release_v(__td[_fi]); if(0)(void)__td[_fi].tag;} free(__td); _ltng_arena_push_once(__fres); })"
                                                    : "({ %schar *__fres = (char *)(%s); for(int _fi=0;_fi<__tl;_fi++){_ltng_arr_release_v(__td[_fi]); if(0)(void)__td[_fi].tag;} free(__td); __fres; })",
                                                    _chain_prefix, _final_expr); }
                                                /* result_type already set by last method */
                                            } else {
                                                /* On error, still emit cleanup if possible */
                                                CE_SNPRINTF_ADD(
                                                    "({ %sfor(int _fi=0;_fi<__tl;_fi++){_ltng_arr_release_v(__td[_fi]); if(0)(void)__td[_fi].tag;} free(__td); (char *)\"0\"; })",
                                                    _chain_prefix);
                                            }
                                            free(arrname); free(lenname); free(capname); goto _arr_method_result_done;
                                        }

                                        /* copy()/slice() in general expression: create temp array,
                                           allow chaining, return final scalar or formatted array. */
                                        if ((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                                            (strcmp(mname.value, "copy") == 0 ||
                                             strcmp(mname.value, "slice") == 0)) {
                                            if (lexer_peek(lexer).type != TOKEN_LPAREN) {
                                                error_state_add(parser_errors, mname.line, mname.col, "Expected '(' after array method");
                                                skip_to_newline(lexer);
                                                CE_SNPRINTF_ADD( "0");
                                                free(arrname); free(lenname); free(capname); goto _arr_method_result_done;
                                            }
                                            lexer_next(lexer); /* consume ( */
                                            int _chain_prefix_cap = 16384;
                                            char *_chain_prefix = (char*)malloc(_chain_prefix_cap); if(!_chain_prefix){CE_SNPRINTF_ADD("0");free(arrname); free(lenname); free(capname); goto _arr_method_result_done;} _chain_prefix[0]=0; int _cp = 0;
                                            EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                "LtngValue *__td=NULL; int __tl=0; int __tc=0; ");
                                            if (strcmp(mname.value, "copy") == 0) {
                                                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after copy()");
                                                    CE_GROW(4096);
                                                    skip_to_newline(lexer); CE_SNPRINTF_ADD( "0"); free(arrname); free(lenname); free(capname); goto _arr_method_result_done;
                                                }
                                                lexer_next(lexer); /* consume ) */
                                                EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                    "_ltng_arr_copy(%s, &__td, &__tl, &__tc, %s); ",
                                                    arrname, lenname);
                                            } else { /* slice */
                                                char *s0 = (char*)malloc(256); int s0_cap256 = 256; char *s1 = (char*)malloc(256); int s1_cap256 = 256;
                                                CE_GROW(4096);
                                                if (!s0 || !s1) { free(s0); free(s1); CE_SNPRINTF_ADD( "0"); free(arrname); free(lenname); free(capname); goto _arr_method_result_done; }
                                                s0[0]=0; s1[0]=0;
                                                collect_expression(lexer, table, &s0, &s0_cap256, 1, 1, NULL, NULL, NULL, NULL);
                                                if (lexer_peek(lexer).type != TOKEN_COMMA) {
                                                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ',' after slice start");
                                                    CE_GROW(4096);
                                                    skip_to_newline(lexer); free(s0); free(s1); CE_SNPRINTF_ADD( "0"); free(arrname); free(lenname); free(capname); goto _arr_method_result_done;
                                                }
                                                lexer_next(lexer); /* , */
                                                collect_expression(lexer, table, &s1, &s1_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after slice end");
                                                    CE_GROW(4096);
                                                    skip_to_newline(lexer); free(s0); free(s1); CE_SNPRINTF_ADD( "0"); free(arrname); free(lenname); free(capname); goto _arr_method_result_done;
                                                }
                                                lexer_next(lexer); /* ) */
                                                EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,
                                                    "_ltng_arr_slice(%s, %s, (int)(%s), (int)(%s), &__td, &__tl, &__tc); ",
                                                    arrname, lenname, s0, s1);
                                                free(s0); free(s1);
                                            }
                                            const char *_wa = "__td", *_wl = "__tl", *_wc = "__tc";
                                            int _final_expr_cap = 4096;
                                            char *_final_expr = (char*)calloc(1,_final_expr_cap);
                                            if(!_final_expr){ CE_SNPRINTF_ADD("0"); free(arrname); free(lenname); free(capname); goto _arr_method_result_done; }
                                            int _chain_err = 0;
                                            int _has_scalar_result = 0;
                                            int _chain_step = 0;
                                            /* check for chained array methods */
                                            Token _cm = {0};
                                            int _has_chain = 0;
                                            if (lexer_peek(lexer).type == TOKEN_DOT) {
                                                int saved_cdot = lexer->current;
                                                lexer_next(lexer);
                                                Token nm = lexer_peek(lexer);
                                                if ((nm.type == TOKEN_IDENT || token_is_name(nm)) &&
                                                    (strcmp(nm.value, "push")==0 || strcmp(nm.value, "pop")==0 ||
                                                     strcmp(nm.value, "insert")==0 || strcmp(nm.value, "remove")==0 ||
                                                     strcmp(nm.value, "contains")==0 || strcmp(nm.value, "indexof")==0 ||
                                                     strcmp(nm.value, "sort")==0 || strcmp(nm.value, "reverse")==0 ||
                                                     strcmp(nm.value, "length")==0)) {
                                                    lexer_next(lexer);
                                                    _cm = nm; _has_chain = 1;
                                                } else { lexer->current = saved_cdot; }
                                            }
                                            while (_has_chain && !_chain_err) {
                                                _chain_step++;
                                                if (strcmp(_cm.value, "length") == 0) {
                                                    _has_scalar_result = 1;
                                                    BUF_SET(&_final_expr, &_final_expr_cap,"({ _ltng_retbuf_fmt(\"%%d\", (int)(%s)); })", _wl);
                                                    _has_chain = 0;
                                                    continue;
                                                }
                                                if (lexer_peek(lexer).type != TOKEN_LPAREN) { _chain_err = 1; break; }
                                                lexer_next(lexer);
                                                _has_scalar_result = 1;
                                                if (strcmp(_cm.value, "push") == 0) {
                                                    char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(!arg_expr){_chain_err=1;break;} arg_expr[0]=0;
                                                    VarType at = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                                    if (lexer_peek(lexer).type != TOKEN_RPAREN) { free(arg_expr); _chain_err=1; break; } lexer_next(lexer);
                                                    const char *fmt = (at==TYPE_INT)?"%lld":((at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s");
                                                    const char *cast = (at==TYPE_INT)?"(long long)":((at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"");
                                                    EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp, "char *__apv%d=_ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_push(&%s,&%s,&%s,__apv%d); char *__apr%d=_ltng_retbuf_fmt(\"%%s\",__apv%d); free(__apv%d); ", _chain_step,fmt,cast,arg_expr,_wa,_wl,_wc,_chain_step,_chain_step,_chain_step,_chain_step);
                                                    BUF_SET(&_final_expr, &_final_expr_cap,"__apr%d",_chain_step);
                                                    free(arg_expr);
                                                } else if (strcmp(_cm.value, "pop") == 0) {
                                                    if (lexer_peek(lexer).type == TOKEN_RPAREN) { lexer_next(lexer); EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,"char *__pv%d=_ltng_arr_pop(%s,&%s); ",_chain_step,_wa,_wl); BUF_SET(&_final_expr, &_final_expr_cap,"__pv%d",_chain_step); }
                                                    else { char *ie = (char*)malloc(256); int ie_cap256 = 256; if(!ie){_chain_err=1;break;} ie[0]=0; collect_expression(lexer,table,&ie, &ie_cap256,1,0,NULL,NULL,NULL,NULL); if(lexer_peek(lexer).type!=TOKEN_RPAREN){free(ie);_chain_err=1;break;} lexer_next(lexer); EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,"char *__pv%d=_ltng_arr_pop_index(%s,&%s,(int)(%s)); ",_chain_step,_wa,_wl,ie); BUF_SET(&_final_expr, &_final_expr_cap,"__pv%d",_chain_step); free(ie); }
                                                } else if (strcmp(_cm.value, "insert") == 0) {
                                                    char *ie = (char*)malloc(256); int ie_cap256 = 256; if(!ie){_chain_err=1;break;} ie[0]=0; collect_expression(lexer,table,&ie, &ie_cap256,1,1,NULL,NULL,NULL,NULL);
                                                    if(lexer_peek(lexer).type!=TOKEN_COMMA){free(ie);_chain_err=1;break;} lexer_next(lexer);
                                                    char *ae = (char*)malloc(256); int ae_cap256 = 256; if(!ae){free(ie);_chain_err=1;break;} ae[0]=0; VarType at=collect_expression(lexer,table,&ae, &ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                                    if(lexer_peek(lexer).type!=TOKEN_RPAREN){free(ae);free(ie);_chain_err=1;break;} lexer_next(lexer);
                                                    const char *fmt = (at==TYPE_INT)?"%lld":((at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s");
                                                    const char *cast = (at==TYPE_INT)?"(long long)":((at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"");
                                                    EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,"char *__aiv%d=_ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_insert(&%s,&%s,&%s,(int)(%s),__aiv%d); char *__air%d=_ltng_retbuf_fmt(\"%%s\",__aiv%d); free(__aiv%d); ",_chain_step,fmt,cast,ae,_wa,_wl,_wc,ie,_chain_step,_chain_step,_chain_step,_chain_step);
                                                    BUF_SET(&_final_expr, &_final_expr_cap,"__air%d",_chain_step);
                                                    free(ae); free(ie);
                                                } else if (strcmp(_cm.value, "remove") == 0) {
                                                    char *ie = (char*)malloc(256); int ie_cap256 = 256; if(!ie){_chain_err=1;break;} ie[0]=0; collect_expression(lexer,table,&ie, &ie_cap256,1,0,NULL,NULL,NULL,NULL);
                                                    if(lexer_peek(lexer).type!=TOKEN_RPAREN){free(ie);_chain_err=1;break;} lexer_next(lexer);
                                                    EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,"char *__rv%d=_ltng_arr_pop_index(%s,&%s,(int)(%s)); ",_chain_step,_wa,_wl,ie);
                                                    BUF_SET(&_final_expr, &_final_expr_cap,"__rv%d",_chain_step);
                                                    free(ie);
                                                } else if (strcmp(_cm.value, "sort") == 0) {
                                                    if(lexer_peek(lexer).type!=TOKEN_RPAREN){_chain_err=1;break;} lexer_next(lexer);
                                                    EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,"_ltng_arr_sort(%s,%s); ",_wa,_wl);
                                                    BUF_SET(&_final_expr, &_final_expr_cap,"({ _ltng_retbuf_fmt(\"true\"); })");
                                                } else if (strcmp(_cm.value, "reverse") == 0) {
                                                    if(lexer_peek(lexer).type!=TOKEN_RPAREN){_chain_err=1;break;} lexer_next(lexer);
                                                    EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,"_ltng_arr_reverse(%s,%s); ",_wa,_wl);
                                                    BUF_SET(&_final_expr, &_final_expr_cap,"({ _ltng_retbuf_fmt(\"true\"); })");
                                                } else if (strcmp(_cm.value, "contains") == 0) {
                                                    char *ae = (char*)malloc(256); int ae_cap256 = 256; if(!ae){_chain_err=1;break;} ae[0]=0; VarType at=collect_expression(lexer,table,&ae, &ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                                    if(lexer_peek(lexer).type!=TOKEN_RPAREN){free(ae);_chain_err=1;break;} lexer_next(lexer);
                                                    const char *fmt = (at==TYPE_INT)?"%lld":((at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s");
                                                    const char *cast = (at==TYPE_INT)?"(long long)":((at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"");
                                                    EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,"char *__cv%d=_ltng_ds_fmt(\"%s\",%s(%s)); int __cr%d=_ltng_arr_contains(%s,%s,__cv%d); free(__cv%d); ",_chain_step,fmt,cast,ae,_chain_step,_wa,_wl,_chain_step,_chain_step);
                                                    BUF_SET(&_final_expr, &_final_expr_cap,"({ _ltng_retbuf_fmt(\"%%s\",__cr%d?\"true\":\"false\"); })",_chain_step);
                                                    free(ae);
                                                } else if (strcmp(_cm.value, "indexof") == 0) {
                                                    char *ae = (char*)malloc(256); int ae_cap256 = 256; if(!ae){_chain_err=1;break;} ae[0]=0; VarType at=collect_expression(lexer,table,&ae, &ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                                    if(lexer_peek(lexer).type!=TOKEN_RPAREN){free(ae);_chain_err=1;break;} lexer_next(lexer);
                                                    const char *fmt = (at==TYPE_INT)?"%lld":((at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s");
                                                    const char *cast = (at==TYPE_INT)?"(long long)":((at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"");
                                                    EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,"char *__iv%d=_ltng_ds_fmt(\"%s\",%s(%s)); int __ir%d=_ltng_arr_indexof(%s,%s,__iv%d); free(__iv%d); ",_chain_step,fmt,cast,ae,_chain_step,_wa,_wl,_chain_step,_chain_step);
                                                    BUF_SET(&_final_expr, &_final_expr_cap,"({ _ltng_retbuf_fmt(\"%%d\",__ir%d); })",_chain_step);
                                                } else if (strcmp(_cm.value, "copy") == 0) {
                                                    if(lexer_peek(lexer).type!=TOKEN_RPAREN){_chain_err=1;break;} lexer_next(lexer);
                                                    if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                                                        lexer_next(lexer);
                                                        char *_ix=(char*)malloc(256); int _ix_cap256 = 256; if(!_ix){_chain_err=1;break;} _ix[0]=0;
                                                        collect_expression(lexer,table,&_ix,&_ix_cap256,1,0,NULL,NULL,NULL,NULL);
                                                        if(lexer_peek(lexer).type==TOKEN_RBRACKET) lexer_next(lexer);
                                                        BUF_SET(&_final_expr, &_final_expr_cap,"({ int __i=(int)(%s); if(__i>0)__i--; else if(__i<0)__i=__tl+__i; (__i>=0&&__i<__tl)?_ltng_ds_new(_ltng_v_cstr(__td[__i])):_ltng_ds_new(\"\"); })",_ix);
                                                        free(_ix); _has_scalar_result=1;
                                                    } else { _has_scalar_result=0; }
                                                } else if (strcmp(_cm.value, "slice") == 0) {
                                                    char *s0=(char*)malloc(256), *s1=(char*)malloc(256); int s0_cap256 = 256; int s1_cap256 = 256;
                                                    if(!s0||!s1){free(s0);free(s1);_chain_err=1;break;} s0[0]=0;s1[0]=0;
                                                    collect_expression(lexer,table,&s0,&s0_cap256,1,1,NULL,NULL,NULL,NULL);
                                                    if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                                                    collect_expression(lexer,table,&s1,&s1_cap256,1,0,NULL,NULL,NULL,NULL);
                                                    if(lexer_peek(lexer).type!=TOKEN_RPAREN){free(s0);free(s1);_chain_err=1;break;} lexer_next(lexer);
                                                    EXPR_APPEND(_chain_prefix, _chain_prefix_cap, _cp,"{ LtngValue *__ns=NULL; int __nl=0,__nc=0; _ltng_arr_slice(__td,__tl,(int)(%s),(int)(%s),&__ns,&__nl,&__nc); for(int _fi=0;_fi<__tl;_fi++){_ltng_arr_release_v(__td[_fi]); if(0)(void)__td[_fi].tag;} free(__td); __td=__ns; __tl=__nl; __tc=__nc; } ",s0,s1);
                                                    free(s0); free(s1);
                                                    if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                                                        lexer_next(lexer);
                                                        char *_ix=(char*)malloc(256); int _ix_cap256 = 256; if(!_ix){_chain_err=1;break;} _ix[0]=0;
                                                        collect_expression(lexer,table,&_ix,&_ix_cap256,1,0,NULL,NULL,NULL,NULL);
                                                        if(lexer_peek(lexer).type==TOKEN_RBRACKET) lexer_next(lexer);
                                                        BUF_SET(&_final_expr, &_final_expr_cap,"({ int __i=(int)(%s); if(__i>0)__i--; else if(__i<0)__i=__tl+__i; (__i>=0&&__i<__tl)?_ltng_ds_new(_ltng_v_cstr(__td[__i])):_ltng_ds_new(\"\"); })",_ix);
                                                        free(_ix); _has_scalar_result=1;
                                                    } else { _has_scalar_result=0; }
                                                } else { _chain_err=1; break; }
                                                /* next chain? */
                                                _has_chain = 0;
                                                if (lexer_peek(lexer).type == TOKEN_DOT) {
                                                    int sd = lexer->current; lexer_next(lexer); Token nm = lexer_peek(lexer);
                                                    if ((nm.type==TOKEN_IDENT||token_is_name(nm)) &&
                                                        (strcmp(nm.value,"push")==0||strcmp(nm.value,"pop")==0||strcmp(nm.value,"insert")==0||strcmp(nm.value,"remove")==0||strcmp(nm.value,"contains")==0||strcmp(nm.value,"indexof")==0||strcmp(nm.value,"sort")==0||strcmp(nm.value,"reverse")==0||strcmp(nm.value,"length")==0||strcmp(nm.value,"copy")==0||strcmp(nm.value,"slice")==0)) { lexer_next(lexer); _cm=nm; _has_chain=1; }
                                                    else lexer->current = sd;
                                                }
                                            }
                                            if (_chain_err) { CE_SNPRINTF_ADD("0"); free(arrname); free(lenname); free(capname); goto _arr_method_result_done; }
                                            int _result_is_array = 0;
                                            if (!_has_scalar_result) {
                                                /* No chain - return array handle (ah-pack) */
                                                BUF_SET(&_final_expr, &_final_expr_cap, "_ltng_ah_pack(__td, __tl, __tc)");
                                                _result_is_array = 1;
                                            }
                                            { int _fres_ap = (strstr(_final_expr, "_ltng_ah_pack(") == NULL && strstr(_final_expr, "_ltng_arena_push(") == NULL);
                                            CE_SNPRINTF_ADD(_fres_ap
                                                ? "({ %schar *__fres=(char*)(%s); for(int _fi=0;_fi<__tl;_fi++){_ltng_arr_release_v(__td[_fi]); if(0)(void)__td[_fi].tag;} free(__td); _ltng_arena_push_once(__fres); })"
                                                : "({ %schar *__fres=(char*)(%s); for(int _fi=0;_fi<__tl;_fi++){_ltng_arr_release_v(__td[_fi]); if(0)(void)__td[_fi].tag;} free(__td); __fres; })",
                                                _chain_prefix, _final_expr); }
                                            result_type = _result_is_array ? TYPE_ARRAY : TYPE_STRING;
                                            free(arrname); free(lenname); free(capname); goto _arr_method_result_done;
                                        }

                                        /* Not a recognized array operation - rewind to the dot */
                                        lexer->current = saved_dot;
                                    }
                                }
                                /* Plain array variable reference: emit ah handle for expression contexts.
                                   But if followed by [index] or unrecognized .method, let later handlers deal with it. */
                                {
                                    Token _nxt2 = lexer_peek(lexer);
                                    if (_nxt2.type == TOKEN_LBRACKET) {
                                        /* let array-access handler below handle it */
                                        break;
                                    }
                                }
                                CE_SNPRINTF_ADD(
                                    "_ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap)", cname, cname, cname);
                                if (!type_locked) result_type = TYPE_ARRAY;
                                pending_divmod = 0; pending_mod_op_pos = -1;
                                break;
                        }
                    }
                }
                /* check for postfix ++ or -- */
                {
                    Token nxt = lexer_peek(lexer);
                    if (nxt.type == TOKEN_PLUS_PLUS || nxt.type == TOKEN_MINUS_MINUS) {
                        lexer_next(lexer); /* consume postfix op */
                        if (!is_bool_value(tok.value) && !is_type_keyword(tok.value) && !is_ltng_reserved(tok.value)) {
                            char *mangled2 = mangle_name_alloc(tok.value);
                            if (symbol_table_has(table, mangled2) && !symbol_table_is_const(table, mangled2)) {
                                /* Rewind output: replace variable conversion with statement expression */
                                pos = saved_pos;
                                if (nxt.type == TOKEN_PLUS_PLUS) {
                                    VarType vt = symbol_table_get(table, mangled2);
                                    if (vt == TYPE_FLOAT || vt == TYPE_NUM) {
                                        CE_SNPRINTF_ADD(
                                            "({ double _t = atof(%s); snprintf(%s, sizeof(%s), \"%%g\", _t + 1.0); _t; })",
                                            mangled2, mangled2, mangled2);
                                        if (!type_locked) result_type = vt;
                                    } else if (vt == TYPE_BOOL) {
                                        CE_SNPRINTF_ADD(
                                            "({ long long _t = (long long)(%s[0]=='t'||%s[0]=='1'?1:0); snprintf(%s, sizeof(%s), \"%%lld\", _t + 1); _t; })",
                                            mangled2, mangled2, mangled2, mangled2);
                                        if (!type_locked) result_type = TYPE_INT;
                                    } else {
                                        CE_SNPRINTF_ADD(
                                            "({ long long _t = (long long)atoll(%s); snprintf(%s, sizeof(%s), \"%%lld\", _t + 1); _t; })",
                                            mangled2, mangled2, mangled2);
                                        if (!type_locked) result_type = TYPE_INT;
                                    }
                                } else { /* MINUS_MINUS */
                                    VarType vt = symbol_table_get(table, mangled2);
                                    if (vt == TYPE_FLOAT || vt == TYPE_NUM) {
                                        CE_SNPRINTF_ADD(
                                            "({ double _t = atof(%s); snprintf(%s, sizeof(%s), \"%%g\", _t - 1.0); _t; })",
                                            mangled2, mangled2, mangled2);
                                        if (!type_locked) result_type = vt;
                                    } else if (vt == TYPE_BOOL) {
                                        CE_SNPRINTF_ADD(
                                            "({ long long _t = (long long)(%s[0]=='t'||%s[0]=='1'?1:0); snprintf(%s, sizeof(%s), \"%%lld\", _t - 1); _t; })",
                                            mangled2, mangled2, mangled2, mangled2);
                                        if (!type_locked) result_type = TYPE_INT;
                                    } else {
                                        CE_SNPRINTF_ADD(
                                            "({ long long _t = (long long)atoll(%s); snprintf(%s, sizeof(%s), \"%%lld\", _t - 1); _t; })",
                                            mangled2, mangled2, mangled2);
                                        if (!type_locked) result_type = TYPE_INT;
                                    }
                                }
                                free(mangled2);
                                continue;
                            } else {
                                pos = saved_pos;
                                CE_SNPRINTF_ADD(
                                    "({ snprintf(%s, sizeof(%s), \"%%s\", %s); %s; })",
                                    mangled2, mangled2, mangled2, mangled2);
                                free(mangled2);
                                continue;
                            }
                        }
                    }
                }
                /* Array access: x[1], m[1][1], t[1][1][1] (1-based, negative wraps) */
                {
                    Token nxt = lexer_peek(lexer);
                    if (nxt.type == TOKEN_LBRACKET) {
                        char *mangled = mangle_name_alloc(tok.value);
                        VarType vt = symbol_table_get(table, mangled);

                        if (vt == TYPE_ARRAY) {
                            Token _idx1s = (lexer->current + 1 < lexer->count) ? lexer->tokens[lexer->current + 1] : nxt;
                            /* Ambiguous param base: unified object/array computed-key dispatch.
                             * Handles o["lit"], o[k], o[getKey()], o[pre+suf], negative numeric strings etc.
                             * Keep real numeric literal / locked-numeric local keys on the existing array path. */
                            if (symbol_table_is_param(table, mangled)) {
                                int _is_num_lit_key = (_idx1s.type == TOKEN_INT_LIT || _idx1s.type == TOKEN_FLOAT_LIT);
                                int _is_neg_num_lit = (_idx1s.type == TOKEN_MINUS && lexer->current + 2 < lexer->count &&
                                    (lexer->tokens[lexer->current + 2].type == TOKEN_INT_LIT || lexer->tokens[lexer->current + 2].type == TOKEN_FLOAT_LIT));
                                int _is_num_ident = 0;
                                if (!_is_num_lit_key && !_is_neg_num_lit && _idx1s.type == TOKEN_IDENT) {
                                    char *_kmn = mangle_name_alloc(_idx1s.value);
                                    if (!symbol_table_is_param(table, _kmn)) {
                                        VarType _kvtn = symbol_table_get(table, _kmn);
                                        if (_kvtn == TYPE_INT || _kvtn == TYPE_FLOAT || _kvtn == TYPE_NUM) _is_num_ident = 1;
                                    }
                                    free(_kmn);
                                }
                                if (!_is_num_lit_key && !_is_neg_num_lit && !_is_num_ident) {
                                    lexer_next(lexer); /* [ */
                                    Token _kst = lexer_peek(lexer);
                                    char *_kexpr = (char*)malloc(256); int _kcap=256; if(_kexpr) _kexpr[0]=0;
                                    VarType _kvt2 = collect_expression(lexer, table, &_kexpr, &_kcap, 1, 0, NULL, NULL, NULL, NULL);
                                    Token _k_end = lexer_peek(lexer);
                                    char *_ksrc = NULL;
                                    if (lexer->source && _kst.line > 0 && _k_end.line > 0) {
                                        char *_ksrc_raw = ltng_src_slice(lexer->source, _kst.line, _kst.col, _k_end.line, _k_end.col);
                                        _ksrc = ltng_trim_ws_dup(_ksrc_raw);
                                        free(_ksrc_raw);
                                    }
                                    if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer);
                                    else {
                                        error_state_add(parser_errors, _k_end.line, _k_end.col, "Expected ']' after object key expression");
                                        free(_kexpr); free(_ksrc); free(mangled);
                                        skip_to_newline(lexer);
                                        return TYPE_NULL;
                                    }
                                    const char *cname2 = symbol_table_get_cname(table, mangled);
                                    if (!cname2 || !cname2[0]) cname2 = mangled;
                                    char *_kstr = ltng_kstr_expr(_kexpr ? _kexpr : "\"\"", _kvt2);
                                    /* build unified read */
                                    char *_cur = NULL;
                                    if (_ksrc && _ksrc[0] && !strstr(_ksrc, "*/")) {
                                        _cur = _ltng_cfmt("({ /*ltngobj:*/ /*ltngksrc:%s*/ const char *__okk=%s; const char *__oks=__okk?__okk:\"\"; _ltng_objh *__oh=_ltng_objh_unbox(%s); char *__ov; if(__oh){ __ov=_ltng_arena_dsnew(_ltng_objh_get(__oh,__oks)); } else { _ltng_ah *__ah=_ltng_ah_unbox(%s); long long __n=__ah?__ah->len:0; char *__ke=NULL; double __kd=strtod(__oks,&__ke); int __num=(__ke!=__oks && *__ke=='\\0' && __kd<1e15 && __kd>-1e15); long long __i=__num?(long long)__kd:0; __i=(__i>0)?(__i-1):((__i<0)?(__n+__i):-1); __ov=(__ah && __num && __i>=0 && __i<__n)?_ltng_arena_dsnew(_ltng_v_cstr(__ah->d[__i])):_ltng_arena_dsnew(\"\"); } __ov; })", _ksrc, _kstr ? _kstr : "(const char*)(\"\")", cname2, cname2);
                                    } else {
                                        _cur = _ltng_cfmt("({ /*ltngobj:*/ const char *__okk=%s; const char *__oks=__okk?__okk:\"\"; _ltng_objh *__oh=_ltng_objh_unbox(%s); char *__ov; if(__oh){ __ov=_ltng_arena_dsnew(_ltng_objh_get(__oh,__oks)); } else { _ltng_ah *__ah=_ltng_ah_unbox(%s); long long __n=__ah?__ah->len:0; char *__ke=NULL; double __kd=strtod(__oks,&__ke); int __num=(__ke!=__oks && *__ke=='\\0' && __kd<1e15 && __kd>-1e15); long long __i=__num?(long long)__kd:0; __i=(__i>0)?(__i-1):((__i<0)?(__n+__i):-1); __ov=(__ah && __num && __i>=0 && __i<__n)?_ltng_arena_dsnew(_ltng_v_cstr(__ah->d[__i])):_ltng_arena_dsnew(\"\"); } __ov; })", _kstr ? _kstr : "(const char*)(\"\")", cname2, cname2);
                                    }
                                    /* chained .field / ["lit"] suffixes on result */
                                    while (_cur) {
                                        if (lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 1 < lexer->count) {
                                            Token _nf2 = lexer->tokens[lexer->current + 1];
                                            Token _nf3 = (lexer->current + 2 < lexer->count) ? lexer->tokens[lexer->current + 2] : _nf2;
                                            if (!(_nf2.type == TOKEN_IDENT || token_is_name(_nf2))) break;
                                            if (_nf3.type == TOKEN_LPAREN && is_function_name_scoped(table, _nf2.value)) break;
                                            lexer_next(lexer); Token _nft = lexer_next(lexer);
                                            char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                            free(_cur); _cur = _next; continue;
                                        }
                                        if (lexer_peek(lexer).type == TOKEN_LBRACKET && lexer->current + 2 < lexer->count &&
                                            lexer->tokens[lexer->current + 1].type == TOKEN_STRING &&
                                            lexer->tokens[lexer->current + 2].type == TOKEN_RBRACKET) {
                                            lexer_next(lexer); Token _nft = lexer_next(lexer); lexer_next(lexer);
                                            char *_next = _ltng_cfmt("_ltng_objh_field(%s, \"%s\")", _cur, _nft.value);
                                            free(_cur); _cur = _next; continue;
                                        }
                                        break;
                                    }
                                    if (_cur) { CE_SNPRINTF_ADD("%s", _cur); free(_cur); }
                                    free(_kstr); free(_kexpr); free(_ksrc);
                                    if (!type_locked) result_type = TYPE_NULL;
                                    array_access_used = 1;
                                    free(mangled);
                                    continue;
                                }
                            }
                            int idx_cap_ie = 4, index_count = 0;
                            char **index_exprs = (char**)malloc(idx_cap_ie * sizeof(char*));
                            if (!index_exprs) { error_state_add(parser_errors, nxt.line, nxt.col, "Out of memory"); skip_to_newline(lexer); return TYPE_NULL; }
                            int index_error = 0;

                            while (nxt.type == TOKEN_LBRACKET) {
                                lexer_next(lexer); /* consume [ */
                                if (index_count >= idx_cap_ie) {
                                    int nc = idx_cap_ie * 2; char **nb = (char**)realloc(index_exprs, nc*sizeof(char*));
                                    if (!nb) { index_error = 1; break; }
                                    index_exprs = nb; idx_cap_ie = nc;
                                }
                                index_exprs[index_count] = (char*)malloc(256);
                                if (!index_exprs[index_count]) { index_error = 1; break; }
                                index_exprs[index_count][0] = 0;
                                {
                                    Token _idx_peek = lexer_peek(lexer);
                                    if (_idx_peek.type == TOKEN_STRING || _idx_peek.type == TOKEN_CHAR ||
                                        (_idx_peek.type == TOKEN_IDENT && (strcmp(_idx_peek.value, "true")==0 || strcmp(_idx_peek.value, "false")==0 || strcmp(_idx_peek.value, "null")==0))) {
                                        error_state_add(parser_errors, _idx_peek.line, _idx_peek.col,
                                            "Array index must be numeric");
                                    } else if (_idx_peek.type == TOKEN_IDENT) {
                                        Token _nxt_idx = (lexer->current + 1 < lexer->count) ? lexer->tokens[lexer->current + 1] : _idx_peek;
                                        if (_nxt_idx.type == TOKEN_RBRACKET) {
                                            char *_im = mangle_name_alloc(_idx_peek.value);
                                            VarType _ivt = symbol_table_get(table, _im);
                                            int _ilk = symbol_table_get_locked(table, _im);
                                            free(_im);
                                            if (_ilk && _ivt != TYPE_INT && _ivt != TYPE_FLOAT && _ivt != TYPE_NUM) {
                                                error_state_add(parser_errors, _idx_peek.line, _idx_peek.col,
                                                    "Array index must be numeric");
                                            }
                                        }
                                    }
                                }
                                int _saved_fn = g_force_next_dyn_numeric;
                                int _idx_cap256 = 256; VarType _idx_t = collect_expression(lexer, table, &index_exprs[index_count], &_idx_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                g_force_next_dyn_numeric = _saved_fn;
                                if (_idx_t == TYPE_ARRAY) {
                                    error_state_add(parser_errors, nxt.line, nxt.col,
                                        "Array index must be numeric");
                                }
                                Token rbracket = lexer_peek(lexer);
                                if (rbracket.type != TOKEN_RBRACKET) {
                                    error_state_add(parser_errors, rbracket.line, rbracket.col,
                                        "Expected ']' after array index");
                                    skip_to_newline(lexer);
                                    index_error = 1;
                                    break;
                                }
                                lexer_next(lexer); /* consume ] */
                                index_count++;
                                nxt = lexer_peek(lexer);
                            }

                            if (!index_error && index_count > 0) {
                                int *dims = NULL;
                                int dim_count = 0;
                                int have_dims = symbol_table_get_array_dims(
                                    table, mangled, &dims, &dim_count);

                                if (!have_dims) {
                                    /* Unknown/legacy arrays behave like 1D. */
                                    dim_count = 1;
                                    dims = malloc(sizeof(int));
                                    dims[0] = 0;
                                }

                                if (index_count == dim_count) {
                                    char *arrname = _ltng_cfmt("%s__ah->d", mangled);
                                    char *lenname = _ltng_cfmt("%s__ah->len", mangled);
                                    Token _dot_after = lexer_peek(lexer);
                                    int _is_obj_field = (_dot_after.type == TOKEN_DOT);
                                    /* Check for UDM method call on array element: arr[i].method(...) */
                                    int _is_obj_method = 0;
                                    if (_is_obj_field && lexer->current + 2 < lexer->count) {
                                        Token _mt = lexer->tokens[lexer->current + 1];
                                        Token _mp = lexer->tokens[lexer->current + 2];
                                        if ((_mt.type == TOKEN_IDENT || token_is_name(_mt)) && _mp.type == TOKEN_LPAREN &&
                                            is_function_name_scoped(table, _mt.value)) {
                                            _is_obj_method = 1;
                                        }
                                    }
                                    if (_is_obj_method) {
                                        /* consume . method ( */
                                        lexer_next(lexer); /* . */
                                        Token _mn_tok = lexer_next(lexer); /* method name */
                                        lexer_next(lexer); /* ( */
                                        /* Build element expression */
                                        int _ep_cap = 256; char *_elem_expr = (char*)malloc((size_t)_ep_cap); if(!_elem_expr) _elem_expr = ltng_strdup("\"\"");
                                        int _ep = 0;
                                        #define _EP_ADD(...) do { int _n = snprintf(_elem_expr+_ep, (size_t)(_ep_cap-_ep), __VA_ARGS__); if (_n < 0) _n = 0; if (_ep + _n + 1 >= _ep_cap) { int _nc = _ep_cap; while (_ep + _n + 1 >= _nc) _nc *= 2; char *_nb = (char*)realloc(_elem_expr, (size_t)_nc); if (_nb) { _elem_expr = _nb; _ep_cap = _nc; _n = snprintf(_elem_expr+_ep, (size_t)(_ep_cap-_ep), __VA_ARGS__); if (_n < 0) _n = 0; } } _ep += _n; } while(0)
                                        _EP_ADD("({ ");
                                        for (int d = 0; d < index_count; d++) {
                                            if (dim_count == 1) {
                                                _EP_ADD(
                                                    "int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%s); if (__i%d < 0 || __i%d >= %s) __i%d = %s; ",
                                                    d, index_exprs[d], d, d, d, d, d, lenname, d, d, lenname, d, lenname);
                                            } else {
                                                _EP_ADD(
                                                    "int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%d); ",
                                                    d, index_exprs[d], d, d, d, d, d, dims[d]);
                                            }
                                        }
                                        _EP_ADD("int __idx = __i0");
                                        for (int d = 1; d < index_count; d++) _EP_ADD("; __idx = __idx * %d + __i%d", dims[d], d);
                                        _EP_ADD("; _ltng_arr_get(%s, %s, __idx); })", arrname, lenname);
                                        #undef _EP_ADD
                                        ASTNode *recv = create_node(NODE_PARAM, "", _elem_expr);
                                        recv->is_expr = 1; recv->var_type = TYPE_STRING;
                                        ASTNode *call = parse_call_node(lexer, table, _mn_tok.value, _mn_tok.line, _mn_tok.col, recv);
                                        if (call->is_base_assign) call->is_base_assign = 0;
                                        char *cexpr = (char*)malloc(256); int cexpr_cap256 = 256; if(cexpr) cexpr[0]=0;
                                        build_call_cexpr(call, &cexpr, &cexpr_cap256, table);
                                        VarType _chain_rt = TYPE_STRING; int chained_call = append_immediate_call_chains(lexer, table, &cexpr, &cexpr_cap256, &_chain_rt);
                                        VarType crt = chained_call ? _chain_rt : infer_call_result_type(call);
                                        CE_SNPRINTF_ADD("%s", cexpr);
                                        if (!type_locked) result_type = crt;
                                        array_access_used = 1;
                                        free(arrname); free(lenname); free(cexpr); free(_elem_expr);
                                        for(int _ie=0;_ie<index_count;_ie++) free(index_exprs[_ie]);
                                        free(index_exprs); free(dims);
                                        goto _arr_method_result_done;
                                    }
                                    CE_SNPRINTF_ADD( "({ ");
                                    for (int d = 0; d < index_count; d++) {
                                        if (dim_count == 1) {
                                            CE_SNPRINTF_ADD(
                                                "int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%s); if (__i%d < 0 || __i%d >= %s) __i%d = %s; ",
                                                d, index_exprs[d], d, d, d, d, d, lenname, d, d, lenname, d, lenname);
                                        } else {
                                            CE_SNPRINTF_ADD(
                                                "int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%d); ",
                                                d, index_exprs[d], d, d, d, d, d, dims[d]);
                                        }
                                    }
                                    CE_SNPRINTF_ADD( "int __idx = __i0");
                                    for (int d = 1; d < index_count; d++) {
                                        CE_SNPRINTF_ADD("; __idx = __idx * %d + __i%d", dims[d], d);
                                    }
                                    VarType _aet = symbol_table_get_array_elem_type(table, mangled);
                                    int _in_str_ctx = (result_type == TYPE_STRING && !type_locked);
                                    if (_is_obj_field) {
                                        lexer_next(lexer); /* consume . */
                                        Token _fld = lexer_peek(lexer);
                                        const char *_fldname = "";
                                        if (_fld.type == TOKEN_IDENT) { _fldname = _fld.value ? _fld.value : ""; lexer_next(lexer); }
                                        int _is_arr_method = 0;
                                        if ((_fld.type == TOKEN_IDENT || token_is_name(_fld)) && lexer_peek(lexer).type == TOKEN_LPAREN &&
                                            (strcmp(_fldname,"copy")==0||strcmp(_fldname,"slice")==0||strcmp(_fldname,"push")==0||strcmp(_fldname,"pop")==0||strcmp(_fldname,"insert")==0||strcmp(_fldname,"remove")==0||strcmp(_fldname,"sort")==0||strcmp(_fldname,"reverse")==0||strcmp(_fldname,"contains")==0||strcmp(_fldname,"indexof")==0))
                                            _is_arr_method = 1;
                                        int _is_arr_len = ((_fld.type == TOKEN_IDENT || token_is_name(_fld)) && strcmp(_fldname,"length")==0 && lexer_peek(lexer).type != TOKEN_LPAREN);
                                        if (_is_arr_len) {
                                            CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); int __r=__ah?__ah->len:0; __r; })", arrname, lenname);
                                            result_type = TYPE_INT;
                                            array_access_used = 1;
                                        } else if (_is_arr_method) {
                                            lexer_next(lexer); /* ( */
                                            /* read-only/mutating array methods on ah element with write-back */
                                            char *_a0=NULL,*_a1=NULL; VarType _at0=TYPE_NULL,_at1=TYPE_NULL;
                                            if (strcmp(_fldname,"push")==0 || strcmp(_fldname,"remove")==0 || strcmp(_fldname,"contains")==0 || strcmp(_fldname,"indexof")==0) {
                                                _a0=(char*)malloc(256); int _a0_cap256 = 256; if(_a0)_a0[0]=0;
                                                _at0 = collect_expression(lexer,table,&_a0,&_a0_cap256,1,0,NULL,NULL,NULL,NULL);
                                            } else if (strcmp(_fldname,"pop")==0) {
                                                if (lexer_peek(lexer).type != TOKEN_RPAREN) { _a0=(char*)malloc(256); int _a0_cap256 = 256; if(_a0)_a0[0]=0; _at0=collect_expression(lexer,table,&_a0,&_a0_cap256,1,0,NULL,NULL,NULL,NULL); }
                                            } else if (strcmp(_fldname,"insert")==0) {
                                                _a0=(char*)malloc(256); int _a0_cap256 = 256; if(_a0)_a0[0]=0; _at0=collect_expression(lexer,table,&_a0,&_a0_cap256,1,1,NULL,NULL,NULL,NULL);
                                                if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                                                _a1=(char*)malloc(256); int _a1_cap256 = 256; if(_a1)_a1[0]=0; _at1=collect_expression(lexer,table,&_a1,&_a1_cap256,1,0,NULL,NULL,NULL,NULL);
                                            } else if (strcmp(_fldname,"slice")==0) {
                                                _a0=(char*)malloc(256); int _a0_cap256 = 256; if(_a0)_a0[0]=0; _at0=collect_expression(lexer,table,&_a0,&_a0_cap256,1,1,NULL,NULL,NULL,NULL);
                                                if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                                                _a1=(char*)malloc(256); int _a1_cap256 = 256; if(_a1)_a1[0]=0; _at1=collect_expression(lexer,table,&_a1,&_a1_cap256,1,0,NULL,NULL,NULL,NULL);
                                            }
                                            if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                            if (strcmp(_fldname,"copy")==0) {
                                                CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); char *__r=_ltng_ds_new(\"\"); if(__ah){ _ltng_ah *__nc=_ltng_ah_new_copy(__ah->d,__ah->len,__ah->cap); _ltng_ds_setfmt(&__r,\"__ltng_ah:%%llu\",(unsigned long long)(uintptr_t)__nc); } _ltng_arena_push(__r); })", arrname, lenname);
                                                result_type = TYPE_ARRAY;
                                            } else if (strcmp(_fldname,"slice")==0) {
                                                CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); char *__r=_ltng_ds_new(\"\"); if(__ah){ int __s=(int)(%s); int __e=(int)(%s); int __sl=__ah->len; LtngValue *__dd=NULL; int __dl=0,__dc=0; _ltng_arr_slice(__ah->d,__sl,__s,__e,&__dd,&__dl,&__dc); _ltng_ah *__nc=_ltng_ah_new_copy(__dd,__dl,__dc); _ltng_arr_free(__dd,__dl); _ltng_ds_setfmt(&__r,\"__ltng_ah:%%llu\",(unsigned long long)(uintptr_t)__nc); } _ltng_arena_push(__r); })", arrname, lenname, _a0?_a0:"0", _a1?_a1:"0");
                                                result_type = TYPE_ARRAY;
                                            } else if (strcmp(_fldname,"length")==0) {
                                                CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); int __r=__ah?__ah->len:0; __r; })", arrname, lenname);
                                                result_type = TYPE_INT;
                                            } else if (strcmp(_fldname,"push")==0) {
                                                CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); char *__rv=_ltng_ds_new(\"\"); if(__ah){ char *__pv=_ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_push(&__ah->d,&__ah->len,&__ah->cap,__pv); _ltng_ds_set(&__rv,__pv); free(__pv); _ltng_arr_writeback_ah(%s,__idx,__ah); if(0){ (void)(%s); (void)(%s); } } _ltng_arena_push(__rv); })", arrname, lenname, (_at0==TYPE_INT?"%lld":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"%g":"%s"), (_at0==TYPE_INT?"(long long)":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"(double)":""), _a0?_a0:"\"\"", arrname, arrname, arrname);
                                                result_type = TYPE_STRING;
                                            } else if (strcmp(_fldname,"pop")==0) {
                                                if (_a0) CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); char *__rv=_ltng_ds_new(\"\"); if(__ah){ char *__pv=_ltng_arr_pop_index(__ah->d,&__ah->len,(int)(%s)); _ltng_ds_set(&__rv,__pv); _ltng_arr_writeback_ah(%s,__idx,__ah); if(0){ (void)(%s); (void)(%s); } } _ltng_arena_push(__rv); })", arrname, lenname, _a0, arrname, arrname, arrname);
                                                else CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); char *__rv=_ltng_ds_new(\"\"); if(__ah){ char *__pv=_ltng_arr_pop(__ah->d,&__ah->len); _ltng_ds_set(&__rv,__pv); _ltng_arr_writeback_ah(%s,__idx,__ah); if(0){ (void)(%s); (void)(%s); } } _ltng_arena_push(__rv); })", arrname, lenname, arrname, arrname, arrname);
                                                result_type = TYPE_STRING;
                                            } else if (strcmp(_fldname,"sort")==0 || strcmp(_fldname,"reverse")==0) {
                                                CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); if(__ah){ %s(__ah->d,__ah->len); _ltng_arr_writeback_ah(%s,__idx,__ah); if(0){ (void)(%s); (void)(%s); } } \"\"; })", arrname, lenname, strcmp(_fldname,"sort")==0?"_ltng_arr_sort":"_ltng_arr_reverse", arrname, arrname, arrname);
                                                result_type = TYPE_NULL;
                                            } else if (strcmp(_fldname,"contains")==0) {
                                                CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); int __r=0; if(__ah){ char *__cv=_ltng_ds_fmt(\"%s\",%s(%s)); __r=_ltng_arr_contains(__ah->d,__ah->len,__cv); free(__cv);} __r; })", arrname, lenname, (_at0==TYPE_INT?"%lld":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"%g":"%s"), (_at0==TYPE_INT?"(long long)":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"(double)":""), _a0?_a0:"\"\"");
                                                result_type = TYPE_BOOL;
                                            } else if (strcmp(_fldname,"indexof")==0) {
                                                CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); int __r=0; if(__ah){ char *__cv=_ltng_ds_fmt(\"%s\",%s(%s)); __r=_ltng_arr_indexof(__ah->d,__ah->len,__cv); free(__cv);} __r; })", arrname, lenname, (_at0==TYPE_INT?"%lld":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"%g":"%s"), (_at0==TYPE_INT?"(long long)":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"(double)":""), _a0?_a0:"\"\"");
                                                result_type = TYPE_INT;
                                            } else if (strcmp(_fldname,"insert")==0) {
                                                CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); char *__rv=_ltng_ds_new(\"\"); if(__ah){ char *__iv=_ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_insert(&__ah->d,&__ah->len,&__ah->cap,(int)(%s),__iv); _ltng_ds_set(&__rv,__iv); free(__iv); _ltng_arr_writeback_ah(%s,__idx,__ah); if(0){ (void)(%s); (void)(%s); } } _ltng_arena_push(__rv); })", arrname, lenname, (_at1==TYPE_INT?"%lld":(_at1==TYPE_FLOAT||_at1==TYPE_NUM)?"%g":"%s"), (_at1==TYPE_INT?"(long long)":(_at1==TYPE_FLOAT||_at1==TYPE_NUM)?"(double)":""), _a1?_a1:"\"\"", _a0?_a0:"0", arrname, arrname, arrname);
                                                result_type = TYPE_STRING;
                                            } else if (strcmp(_fldname,"remove")==0) {
                                                CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); _ltng_ah *__ah=_ltng_ah_unbox(__av); char *__rv=_ltng_ds_new(\"\"); if(__ah){ char *__pv=_ltng_arr_pop_index(__ah->d,&__ah->len,(int)(%s)); _ltng_ds_set(&__rv,__pv); _ltng_arr_writeback_ah(%s,__idx,__ah); if(0){ (void)(%s); (void)(%s); } } _ltng_arena_push(__rv); })", arrname, lenname, _a0?_a0:"0", arrname, arrname, arrname);
                                                result_type = TYPE_STRING;
                                            } else {
                                                CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); char *__r = _ltng_objh_unbox(__av) ? _ltng_objh_field(__av,\"%s\") : _ltng_str(__av?__av:\"\"); __r; })", arrname, lenname, _fldname);
                                                result_type = TYPE_STRING;
                                            }
                                            free(_a0); free(_a1);
                                            array_access_used = 1;
                                        } else {
                                            CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); char *__r = _ltng_objh_unbox(__av) ? _ltng_objh_field(__av,\"%s\") : _ltng_str(__av?__av:\"\"); __r; })", arrname, lenname, _fldname);
                                            result_type = TYPE_STRING;
                                            array_access_used = 1;
                                        }
                                    } else if (!_in_str_ctx && _aet == TYPE_INT) {
                                        CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); atoll(__av ? __av : \"\"); })", arrname, lenname);
                                        if (!type_locked) result_type = TYPE_INT;
                                    } else if (!_in_str_ctx && (_aet == TYPE_FLOAT || _aet == TYPE_NUM)) {
                                        CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); atof(__av ? __av : \"\"); })", arrname, lenname);
                                        if (!type_locked) result_type = _aet;
                                    } else if (!_in_str_ctx && _aet == TYPE_BOOL) {
                                        CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); (__av && (__av[0]=='t' || __av[0]=='1')) ? 1 : 0; })", arrname, lenname);
                                        if (!type_locked) result_type = TYPE_BOOL;
                                    } else if (!_in_str_ctx && _aet == TYPE_ARRAY) {
                                        CE_SNPRINTF_ADD("; _ltng_arr_get(%s, %s, __idx); })", arrname, lenname);
                                        if (!type_locked) result_type = TYPE_ARRAY;
                                        array_access_used = 1;
                                    } else {
                                        if (_aet == TYPE_STRING || _aet == TYPE_CHAR) {
                                            CE_SNPRINTF_ADD("; _ltng_arr_get(%s, %s, __idx); })", arrname, lenname);
                                            result_type = TYPE_STRING; array_access_used = 1;
                                        } else if (g_force_next_dyn_numeric) {
                                            g_force_next_dyn_numeric = 0;
                                            CE_SNPRINTF_ADD("; const char *__av = _ltng_arr_get(%s, %s, __idx); atof(__av ? __av : \"0\"); })", arrname, lenname);
                                            if (!type_locked) result_type = TYPE_NUM;
                                            has_dynamic_numeric = 1;
                                        } else {
                                            CE_SNPRINTF_ADD("; _ltng_arr_get(%s, %s, __idx); })", arrname, lenname);
                                            /* Unknown elem type: keep dynamic (not forced string) so numeric ops/add_sn work. */
                                            result_type = TYPE_NULL; array_access_used = 1;
                                            has_dynamic_numeric = 1;
                                        }
                                    }
                                    free(arrname); free(lenname);
                                } else if (dim_count == 1 && index_count > 1) {
                                    /* Jagged/nested array: index into array elements (ah handles) at runtime. */
                                    char *arrname = _ltng_cfmt("%s__ah->d", mangled);
                                    char *lenname = _ltng_cfmt("%s__ah->len", mangled);
                                    CE_SNPRINTF_ADD("({ ");
                                    CE_SNPRINTF_ADD("int __i0 = (int)(%s); __i0 = __i0 > 0 ? __i0 - 1 : __i0 + (%s); if (__i0 < 0 || __i0 >= %s) __i0 = %s; ", index_exprs[0], lenname, lenname, lenname);
                                    CE_SNPRINTF_ADD("const char *__av0 = _ltng_arr_get(%s, %s, __i0); ", arrname, lenname);
                                    CE_SNPRINTF_ADD("char *__cur = _ltng_ds_new(__av0 ? __av0 : \"\"); ");
                                    /* save last-level ah/index for write-back */
                                    for (int d = 1; d < index_count; d++) {
                                        if (d == 1)
                                            CE_SNPRINTF_ADD("_ltng_ah *__ah%d = _ltng_ah_unbox(__cur); free(__cur); __cur = _ltng_ds_new(\"\"); int __ii%d = -1; ", d, d);
                                        else
                                            CE_SNPRINTF_ADD("_ltng_ah *__ah%d = _ltng_ah_unbox(__cur); { _ltng_ah *_ch=_ltng_ah_unbox(__cur); _ltng_objh *_co=_ltng_objh_unbox(__cur); if(_ch&&_ch->hdr.rc>1) _ltng_ah_release(_ch); else if(_co&&_co->hdr.rc>1) _ltng_objh_release(_co); } free(__cur); __cur = _ltng_ds_new(\"\"); int __ii%d = -1; ", d, d);
                                        CE_SNPRINTF_ADD("if (__ah%d) { __ii%d = (int)(%s); if(__ii%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __ii%d = __ii%d > 0 ? __ii%d - 1 : __ii%d + (__ah%d->len); if (__ii%d < 0 || __ii%d >= __ah%d->len) __ii%d = -1; ", d, d, index_exprs[d], d, d, d, d, d, d, d, d, d, d);
                                        CE_SNPRINTF_ADD("if (__ii%d >= 0) _ltng_ds_set(&__cur, _ltng_arr_get(__ah%d->d, __ah%d->len, __ii%d)); } ", d, d, d, d);
                                    }
                                    Token _dot_after2 = lexer_peek(lexer);
                                    int _mut_method = 0; const char *_mmname = "";
                                    if (_dot_after2.type == TOKEN_DOT && lexer->current+1 < lexer->count) {
                                        Token _mt2 = lexer->tokens[lexer->current+1];
                                        Token _mp2 = (lexer->current+2 < lexer->count) ? lexer->tokens[lexer->current+2] : _mt2;
                                        if (_mt2.type==TOKEN_IDENT||token_is_name(_mt2)) {
                                            _mmname = _mt2.value ? _mt2.value : "";
                                            if (_mp2.type==TOKEN_LPAREN && (strcmp(_mmname,"push")==0||strcmp(_mmname,"pop")==0||strcmp(_mmname,"insert")==0||strcmp(_mmname,"remove")==0||strcmp(_mmname,"sort")==0||strcmp(_mmname,"reverse")==0||strcmp(_mmname,"contains")==0||strcmp(_mmname,"indexof")==0||strcmp(_mmname,"copy")==0||strcmp(_mmname,"slice")==0))
                                                _mut_method = 1;
                                            else if (strcmp(_mmname,"length")==0 && _mp2.type!=TOKEN_LPAREN)
                                                _mut_method = 2;
                                        }
                                    }
                                                                        if (_mut_method && index_count >= 2) {
                                        /* N-level: a[i]...[k].method() with write-back */
                                        lexer_next(lexer); /* . */ lexer_next(lexer); /* method */
                                        char *_a0=NULL,*_a1=NULL; VarType _at0=TYPE_NULL,_at1=TYPE_NULL;
                                        if (_mut_method == 2) {
                                            CE_SNPRINTF_ADD("_ltng_ah *__lah=_ltng_ah_unbox(__cur); int __rlen=__lah?__lah->len:0; free(__cur); __rlen; })");
                                            result_type = TYPE_INT; array_access_used=1; free(arrname); free(lenname); goto _arr_method_result_done;
                                        }
                                        lexer_next(lexer); /* ( */
                                        if (strcmp(_mmname,"push")==0||strcmp(_mmname,"remove")==0||strcmp(_mmname,"contains")==0||strcmp(_mmname,"indexof")==0) { _a0=(char*)malloc(256); int _a0_cap256 = 256; if(_a0)_a0[0]=0; _at0=collect_expression(lexer,table,&_a0,&_a0_cap256,1,0,NULL,NULL,NULL,NULL); }
                                        else if (strcmp(_mmname,"pop")==0) { if(lexer_peek(lexer).type!=TOKEN_RPAREN){_a0=(char*)malloc(256); int _a0_cap256 = 256; if(_a0)_a0[0]=0; _at0=collect_expression(lexer,table,&_a0,&_a0_cap256,1,0,NULL,NULL,NULL,NULL);} }
                                        else if (strcmp(_mmname,"insert")==0) { _a0=(char*)malloc(256); int _a0_cap256 = 256; if(_a0)_a0[0]=0; _at0=collect_expression(lexer,table,&_a0,&_a0_cap256,1,1,NULL,NULL,NULL,NULL); if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer); _a1=(char*)malloc(256); int _a1_cap256 = 256; if(_a1)_a1[0]=0; _at1=collect_expression(lexer,table,&_a1,&_a1_cap256,1,0,NULL,NULL,NULL,NULL); }
                                        else if (strcmp(_mmname,"slice")==0) { _a0=(char*)malloc(256); int _a0_cap256 = 256; if(_a0)_a0[0]=0; _at0=collect_expression(lexer,table,&_a0,&_a0_cap256,1,1,NULL,NULL,NULL,NULL); if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer); _a1=(char*)malloc(256); int _a1_cap256 = 256; if(_a1)_a1[0]=0; _at1=collect_expression(lexer,table,&_a1,&_a1_cap256,1,0,NULL,NULL,NULL,NULL); }
                                        if (lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                        CE_SNPRINTF_ADD("_ltng_ah *__lah=_ltng_ah_unbox(__cur); char *__rv=_ltng_ds_new(\"\"); ");
                                        if (strcmp(_mmname,"copy")==0) {
                                            CE_SNPRINTF_ADD("if(__lah){ _ltng_ah *__nc=_ltng_ah_new_copy(__lah->d,__lah->len,__lah->cap); _ltng_ds_setfmt(&__rv,\"__ltng_ah:%%llu\",(unsigned long long)(uintptr_t)__nc); } ");
                                            result_type = TYPE_ARRAY;
                                        } else if (strcmp(_mmname,"slice")==0) {
                                            CE_SNPRINTF_ADD("if(__lah){ int __s=(int)(%s); int __e=(int)(%s); int __sl=__lah->len; LtngValue *__dd=NULL; int __dl=0,__dc=0; _ltng_arr_slice(__lah->d,__sl,__s,__e,&__dd,&__dl,&__dc); _ltng_ah *__nc=_ltng_ah_new_copy(__dd,__dl,__dc); _ltng_arr_free(__dd,__dl); _ltng_ds_setfmt(&__rv,\"__ltng_ah:%%llu\",(unsigned long long)(uintptr_t)__nc); } ", _a0?_a0:"0", _a1?_a1:"0");
                                            result_type = TYPE_ARRAY;
                                        } else if (strcmp(_mmname,"length")==0) {
                                            CE_SNPRINTF_ADD("_ltng_ds_free(__rv); __rv=NULL; int __rlen=__lah?__lah->len:0; free(__cur); __rlen; })");
                                            result_type = TYPE_INT; array_access_used=1; free(_a0); free(_a1); free(arrname); free(lenname); goto _arr_method_result_done;
                                        } else if (strcmp(_mmname,"push")==0) {
                                            CE_SNPRINTF_ADD("if(__lah){ char *__pv=_ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_push(&__lah->d,&__lah->len,&__lah->cap,__pv); _ltng_ds_set(&__rv,__pv); free(__pv); } ", (_at0==TYPE_INT?"%lld":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"%g":"%s"), (_at0==TYPE_INT?"(long long)":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"(double)":""), _a0?_a0:"\"\"");
                                            result_type = TYPE_STRING;
                                        } else if (strcmp(_mmname,"pop")==0) {
                                            if (_a0) CE_SNPRINTF_ADD("if(__lah){ char *__pv=_ltng_arr_pop_index(__lah->d,&__lah->len,(int)(%s)); _ltng_ds_set(&__rv,__pv); } ", _a0);
                                            else CE_SNPRINTF_ADD("if(__lah){ char *__pv=_ltng_arr_pop(__lah->d,&__lah->len); _ltng_ds_set(&__rv,__pv); } ");
                                            result_type = TYPE_STRING;
                                        } else if (strcmp(_mmname,"sort")==0||strcmp(_mmname,"reverse")==0) {
                                            CE_SNPRINTF_ADD("if(__lah){ %s(__lah->d,__lah->len); } ", strcmp(_mmname,"sort")==0?"_ltng_arr_sort":"_ltng_arr_reverse");
                                            result_type = TYPE_NULL;
                                        } else if (strcmp(_mmname,"contains")==0) {
                                            CE_SNPRINTF_ADD("int __cr=0; if(__lah){ char *__cv=_ltng_ds_fmt(\"%s\",%s(%s)); __cr=_ltng_arr_contains(__lah->d,__lah->len,__cv); free(__cv);} _ltng_ds_free(__rv); __rv=NULL; free(__cur); ", (_at0==TYPE_INT?"%lld":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"%g":"%s"), (_at0==TYPE_INT?"(long long)":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"(double)":""), _a0?_a0:"\"\"");
                                            /* write-back chain before returning int */
                                            { int _ld = index_count - 1;
                                              CE_SNPRINTF_ADD("if(__lah&&__ah%d&&__ii%d>=0) _ltng_arr_writeback_ah(__ah%d->d,__ii%d,__lah); ", _ld,_ld,_ld,_ld);
                                              for (int _wb = _ld; _wb >= 2; _wb--) {
                                                  CE_SNPRINTF_ADD("if(__ah%d&&__ah%d&&__ii%d>=0) _ltng_arr_writeback_ah(__ah%d->d,__ii%d,__ah%d); ", _wb,_wb-1,_wb-1,_wb-1,_wb-1,_wb);
                                              }
                                              CE_SNPRINTF_ADD("if(__ah1) _ltng_arr_writeback_ah(%s,__i0,__ah1); __cr; })", arrname);
                                            }
                                            result_type = TYPE_BOOL; array_access_used=1; free(_a0); free(_a1); free(arrname); free(lenname); goto _arr_method_result_done;
                                        } else if (strcmp(_mmname,"indexof")==0) {
                                            CE_SNPRINTF_ADD("int __ir=0; if(__lah){ char *__cv=_ltng_ds_fmt(\"%s\",%s(%s)); __ir=_ltng_arr_indexof(__lah->d,__lah->len,__cv); free(__cv);} _ltng_ds_free(__rv); __rv=NULL; free(__cur); ", (_at0==TYPE_INT?"%lld":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"%g":"%s"), (_at0==TYPE_INT?"(long long)":(_at0==TYPE_FLOAT||_at0==TYPE_NUM)?"(double)":""), _a0?_a0:"\"\"");
                                            { int _ld = index_count - 1;
                                              CE_SNPRINTF_ADD("if(__lah&&__ah%d&&__ii%d>=0) _ltng_arr_writeback_ah(__ah%d->d,__ii%d,__lah); ", _ld,_ld,_ld,_ld);
                                              for (int _wb = _ld; _wb >= 2; _wb--) {
                                                  CE_SNPRINTF_ADD("if(__ah%d&&__ah%d&&__ii%d>=0) _ltng_arr_writeback_ah(__ah%d->d,__ii%d,__ah%d); ", _wb,_wb-1,_wb-1,_wb-1,_wb-1,_wb);
                                              }
                                              CE_SNPRINTF_ADD("if(__ah1) _ltng_arr_writeback_ah(%s,__i0,__ah1); __ir; })", arrname);
                                            }
                                            result_type = TYPE_INT; array_access_used=1; free(_a0); free(_a1); free(arrname); free(lenname); goto _arr_method_result_done;
                                        } else if (strcmp(_mmname,"insert")==0) {
                                            CE_SNPRINTF_ADD("if(__lah){ char *__iv=_ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_insert(&__lah->d,&__lah->len,&__lah->cap,(int)(%s),__iv); _ltng_ds_set(&__rv,__iv); free(__iv); } ", (_at1==TYPE_INT?"%lld":(_at1==TYPE_FLOAT||_at1==TYPE_NUM)?"%g":"%s"), (_at1==TYPE_INT?"(long long)":(_at1==TYPE_FLOAT||_at1==TYPE_NUM)?"(double)":""), _a1?_a1:"\"\"", _a0?_a0:"0");
                                            result_type = TYPE_STRING;
                                        } else if (strcmp(_mmname,"remove")==0) {
                                            CE_SNPRINTF_ADD("if(__lah){ char *__pv=_ltng_arr_pop_index(__lah->d,&__lah->len,(int)(%s)); _ltng_ds_set(&__rv,__pv); } ", _a0?_a0:"0");
                                            result_type = TYPE_STRING;
                                        }
                                        /* write-back chain for mutating methods that return string/array */
                                        { int _ld = index_count - 1;
                                          CE_SNPRINTF_ADD("if(__lah&&__ah%d&&__ii%d>=0) _ltng_arr_writeback_ah(__ah%d->d,__ii%d,__lah); ", _ld,_ld,_ld,_ld);
                                          for (int _wb = _ld; _wb >= 2; _wb--) {
                                              CE_SNPRINTF_ADD("if(__ah%d&&__ah%d&&__ii%d>=0) _ltng_arr_writeback_ah(__ah%d->d,__ii%d,__ah%d); ", _wb,_wb-1,_wb-1,_wb-1,_wb-1,_wb);
                                          }
                                          CE_SNPRINTF_ADD("if(__ah1) _ltng_arr_writeback_ah(%s,__i0,__ah1); ", arrname);
                                        }
                                        CE_SNPRINTF_ADD("free(__cur); _ltng_arena_push(__rv); })");
                                        array_access_used = 1; free(_a0); free(_a1); free(arrname); free(lenname);
                                    } else if (_dot_after2.type == TOKEN_DOT) {
                                        lexer_next(lexer);
                                        Token _fld2 = lexer_peek(lexer);
                                        const char *_fldname2 = "";
                                        if (_fld2.type == TOKEN_IDENT) { _fldname2 = _fld2.value ? _fld2.value : ""; lexer_next(lexer); }
                                        CE_SNPRINTF_ADD("char *__r = _ltng_objh_unbox(__cur) ? _ltng_objh_field(__cur,\"%s\") : _ltng_str(__cur?__cur:\"\"); free(__cur); __r; })", _fldname2);
                                        result_type = TYPE_STRING;
                                        array_access_used = 1;
                                        free(arrname); free(lenname);
                                    } else {
                                        CE_SNPRINTF_ADD("_ltng_arena_push(__cur); })");
                                        result_type = TYPE_STRING;
                                        array_access_used = 1;
                                        free(arrname); free(lenname);
                                    }
                                } else {
                                    char *errmsg = _ltng_cfmt("Array '%s' has %d dimension(s) but %d index(es) were given", tok.value, dim_count, index_count);
                                    error_state_add(parser_errors, tok.line, tok.col, errmsg ? errmsg : "");
                                    free(errmsg);
                                    CE_SNPRINTF_ADD( "0");
                                }
                                if (!have_dims) free(dims);
                                for(int _ie=0;_ie<index_count;_ie++) free(index_exprs[_ie]);
                                free(index_exprs);
                            } else if (!index_error) {
                                CE_SNPRINTF_ADD( "0");
                                for(int _ie=0;_ie<index_count;_ie++) free(index_exprs[_ie]);
                                free(index_exprs);
                            } else {
                                for(int _ie=0;_ie<index_count;_ie++) free(index_exprs[_ie]);
                                free(index_exprs);
                            }
                        } else if (vt == TYPE_NULL || vt == TYPE_STRING || vt == TYPE_OBJECT) {
                            /* Dynamic fallback: var may hold an ah handle (jagged) - try runtime indexing */
                            int idx_cap_ie = 4, index_count = 0;
                            char **index_exprs = (char**)malloc(idx_cap_ie * sizeof(char*));
                            int index_error = 0;
                            Token nxt2 = lexer_peek(lexer);
                            while (nxt2.type == TOKEN_LBRACKET) {
                                lexer_next(lexer);
                                if (index_count >= idx_cap_ie) { int nc = idx_cap_ie*2; char **nb=(char**)realloc(index_exprs,nc*sizeof(char*)); if(!nb){index_error=1;break;} index_exprs=nb; idx_cap_ie=nc; }
                                index_exprs[index_count] = (char*)malloc(256);
                                if (!index_exprs[index_count]) { index_error=1; break; }
                                index_exprs[index_count][0] = 0;
                                { int _saved_fn = g_force_next_dyn_numeric; int _idx_cap256 = 256; collect_expression(lexer, table, &index_exprs[index_count], &_idx_cap256, 1, 0, NULL, NULL, NULL, NULL); g_force_next_dyn_numeric = _saved_fn; }
                                Token rb = lexer_peek(lexer);
                                if (rb.type == TOKEN_RBRACKET) lexer_next(lexer);
                                else { index_error = 1; break; }
                                index_count++;
                                nxt2 = lexer_peek(lexer);
                            }
                            if (!index_error && index_count >= 1) {
                                pos = saved_pos;
                                char *cname2 = (char*)symbol_table_get_cname(table, mangled);
                                CE_SNPRINTF_ADD("({ char *__cur = _ltng_ds_new(%s ? %s : \"\"); ", cname2, cname2);
                                for (int d = 0; d < index_count; d++) {
                                    CE_SNPRINTF_ADD("_ltng_ah *__ah%d = _ltng_ah_unbox(__cur); free(__cur); __cur = _ltng_ds_new(\"\"); ", d);
                                    CE_SNPRINTF_ADD("if (__ah%d) { int __ii = (int)(%s); if(__ii==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __ii = __ii > 0 ? __ii - 1 : __ii + (__ah%d->len); if (__ii < 0 || __ii >= __ah%d->len) __ii = -1; ", d, index_exprs[d], d, d);
                                    CE_SNPRINTF_ADD("if (__ii >= 0) _ltng_ds_set(&__cur, _ltng_arr_get(__ah%d->d, __ah%d->len, __ii)); ", d, d);
                                    CE_SNPRINTF_ADD("} ");
                                }
                                Token _dot_after2 = lexer_peek(lexer);
                                if (_dot_after2.type == TOKEN_DOT) {
                                    lexer_next(lexer);
                                    Token _fld2 = lexer_peek(lexer);
                                    const char *_fldname2 = "";
                                    if (_fld2.type == TOKEN_IDENT) { _fldname2 = _fld2.value ? _fld2.value : ""; lexer_next(lexer); }
                                    if (lexer_peek(lexer).type == TOKEN_LPAREN && is_function_name_scoped(table, _fldname2)) {
                                        /* UDM method call on dynamic objh element */
                                        lexer_next(lexer); /* ( */
                                        ASTNode *recv = create_node(NODE_PARAM, "", "_ltng_ds_new(__cur?__cur:\"\")");
                                        recv->is_expr = 1; recv->var_type = TYPE_STRING;
                                        ASTNode *call = parse_call_node(lexer, table, _fld2.value, _fld2.line, _fld2.col, recv);
                                        if (call->is_base_assign) call->is_base_assign = 0;
                                        char *cexpr = (char*)malloc(256); int cexpr_cap256 = 256; if(cexpr) cexpr[0]=0;
                                        build_call_cexpr(call, &cexpr, &cexpr_cap256, table);
                                        VarType crt = infer_call_result_type(call);
                                        CE_SNPRINTF_ADD("char *__r = %s; free(__cur); _ltng_arena_push(__r); })", cexpr);
                                        if (!type_locked) result_type = crt;
                                        free(cexpr);
                                    } else {
                                        CE_SNPRINTF_ADD("char *__r = _ltng_objh_unbox(__cur) ? _ltng_objh_field(__cur,\"%s\") : _ltng_str(__cur?__cur:\"\"); free(__cur); _ltng_arena_push(__r); })", _fldname2);
                                        if (!type_locked) result_type = TYPE_NULL;
                                    }
                                } else {
                                    CE_SNPRINTF_ADD("_ltng_arena_push(__cur); })");
                                    if (!type_locked) result_type = TYPE_NULL;
                                }
                                array_access_used = 1;
                            } else {
                                pos = saved_pos;
                                CE_SNPRINTF_ADD("0");
                            }
                            for (int _ie=0; _ie<index_count; _ie++) free(index_exprs[_ie]);
                            free(index_exprs);
                        } else if (vt == TYPE_NULL || vt == TYPE_STRING) {
                            /* Dynamic: var may hold ah handle string */
                            int idx_cap_ie = 4, index_count = 0;
                            char **index_exprs = (char**)malloc(idx_cap_ie * sizeof(char*));
                            int index_error = 0;
                            Token nxt = lexer_peek(lexer);
                            while (nxt.type == TOKEN_LBRACKET) {
                                lexer_next(lexer);
                                if (index_count >= idx_cap_ie) { int nc=idx_cap_ie*2; char **nb=(char**)realloc(index_exprs,nc*sizeof(char*)); if(!nb){index_error=1;break;} index_exprs=nb; idx_cap_ie=nc; }
                                index_exprs[index_count] = (char*)malloc(256); if(!index_exprs[index_count]){index_error=1;break;} index_exprs[index_count][0]=0;
                                { int _saved_fn = g_force_next_dyn_numeric; int _idx_cap256 = 256; collect_expression(lexer, table, &index_exprs[index_count], &_idx_cap256, 1, 0, NULL, NULL, NULL, NULL); g_force_next_dyn_numeric = _saved_fn; }
                                if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer); else { index_error=1; break; }
                                index_count++;
                                nxt = lexer_peek(lexer);
                            }
                            if (!index_error && index_count > 0) {
                                char *mname = mangle_name_alloc(tok.value);
                                CE_SNPRINTF_ADD("({ char *__cur=_ltng_ds_new(%s?%s:\"\"\"); ", mname, mname);
                                for (int d=0; d<index_count; d++) {
                                    CE_SNPRINTF_ADD("_ltng_ah *__ah%d=_ltng_ah_unbox(__cur); free(__cur); __cur=_ltng_ds_new(\"\"\"); if(__ah%d){ int __ii=(int)(%s); __ii=__ii>0?__ii-1:__ii+__ah%d->len; if(__ii>=0&&__ii<__ah%d->len) _ltng_ds_set(&__cur,_ltng_arr_get(__ah%d->d,__ah%d->len,__ii)); } ", d,d,index_exprs[d],d,d,d,d);
                                }
                                Token _dafter = lexer_peek(lexer);
                                if (_dafter.type == TOKEN_DOT) {
                                    lexer_next(lexer);
                                    Token _fld2 = lexer_peek(lexer);
                                    const char *_fn2=""; if(_fld2.type==TOKEN_IDENT){_fn2 = _fld2.value ? _fld2.value : ""; lexer_next(lexer);} 
                                    CE_SNPRINTF_ADD("char *__r=_ltng_objh_unbox(__cur)?_ltng_objh_field(__cur,\"%s\"):_ltng_str(__cur?__cur:\"\"); free(__cur); _ltng_arena_push(__r); })", _fn2);
                                } else {
                                    CE_SNPRINTF_ADD("_ltng_arena_push(__cur); })");
                                }
                                result_type = TYPE_STRING;
                                array_access_used = 1;
                                free(mname);
                            } else { CE_SNPRINTF_ADD("0"); }
                            for (int _ie=0; _ie<index_count; _ie++) free(index_exprs[_ie]);
                            free(index_exprs);
                        } else {
                            char *errmsg = _ltng_cfmt("Variable '%s' is not an array", tok.value);
                            error_state_add(parser_errors, tok.line, tok.col, errmsg ? errmsg : "");
                            free(errmsg);
                            CE_SNPRINTF_ADD( "0");
                            while (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                                lexer_next(lexer);
                                skip_to_newline(lexer);
                            }
                        }
                    }
                }
                _arr_method_result_done: ;
                }
                break;
            case TOKEN_LBRACKET: {
                /* Array literal as primary expression: [1,2,3] */
                static int _al_lit = 0; _al_lit++;
                char *_al_tmpname = _ltng_cfmt("__al_lit%d", _al_lit);
                char *_al_tmpm = mangle_name_alloc(_al_tmpname);
                free(_al_tmpname);
                ASTNode *_al_arr = create_node(NODE_ARRAY_LIT, _al_tmpm, "");
                if (!parse_array_literal(lexer, table, _al_arr)) {
                    error_state_add(parser_errors, tok.line, tok.col, "Invalid array literal in expression");
                    free(_al_tmpm); free_node_list(_al_arr);
                    CE_SNPRINTF_ADD("0");
                    break;
                }
                symbol_table_add(table, _al_tmpm, TYPE_ARRAY);
                symbol_table_set_array_dims(table, _al_tmpm, _al_arr->array_dim_count, _al_arr->array_dims);
                symbol_table_set_array_elem_type(table, _al_tmpm, _al_arr->array_elem_type);
                symbol_table_set_array_allowed_types(table, _al_tmpm, _al_arr->array_allowed_types);
                const char *_al_cname = symbol_table_get_cname(table, _al_tmpm);
                ASTNode *_al_letn = create_node(NODE_LET, _al_cname, _al_arr->value);
                _al_letn->var_type = TYPE_ARRAY;
                _al_letn->array_dim_count = _al_arr->array_dim_count;
                _al_letn->array_dims = malloc(_al_arr->array_dim_count * sizeof(int));
                for (int _d = 0; _d < _al_arr->array_dim_count; _d++) _al_letn->array_dims[_d] = _al_arr->array_dims[_d];
                _al_letn->array_elem_count = _al_arr->array_elem_count;
                _al_letn->array_elem_type = _al_arr->array_elem_type;
                _al_letn->array_allowed_types = _al_arr->array_allowed_types;
                _al_letn->is_expr = 0;
                emit(_al_letn);
                char *_al_ah = _ltng_cfmt("_ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap)", _al_cname, _al_cname, _al_cname);
                char *_al_cur = _al_ah;
                VarType _al_type = TYPE_ARRAY;
                for (;;) {
                _al_postfix_continue: ;
                    Token _pk = lexer_peek(lexer);
                    if (_pk.type == TOKEN_LBRACKET) {
                        lexer_next(lexer);
                        char *_idxe = (char*)malloc(256); int _idxe_cap256 = 256; if(_idxe) _idxe[0]=0;
                        collect_expression(lexer, table, &_idxe, &_idxe_cap256, 1, 0, NULL,NULL,NULL,NULL);
                        if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer);
                        VarType _aet = symbol_table_get_array_elem_type(table, _al_tmpm);
                        int _in_str_ctx = (result_type == TYPE_STRING && !type_locked);
                        char *_next = NULL;
                        if (!_in_str_ctx && _aet == TYPE_INT) {
                            _next = _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); long long __rv=0; if(__ah){ int __i=(int)(%s); if(__i>0) __i--; else if(__i<0) __i=__ah->len+__i; if(__i>=0&&__i<__ah->len) __rv=atoll(_ltng_v_cstr(__ah->d[__i])); } __rv; })", _al_cur, _idxe);
                            _al_type = TYPE_INT;
                        } else if (!_in_str_ctx && (_aet == TYPE_FLOAT || _aet == TYPE_NUM)) {
                            _next = _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); double __rv=0; if(__ah){ int __i=(int)(%s); if(__i>0) __i--; else if(__i<0) __i=__ah->len+__i; if(__i>=0&&__i<__ah->len) __rv=atof(_ltng_v_cstr(__ah->d[__i])); } __rv; })", _al_cur, _idxe);
                            _al_type = _aet;
                        } else if (!_in_str_ctx && _aet == TYPE_BOOL) {
                            _next = _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); int __rv=0; if(__ah){ int __i=(int)(%s); if(__i>0) __i--; else if(__i<0) __i=__ah->len+__i; if(__i>=0&&__i<__ah->len){ const char *__v=_ltng_v_cstr(__ah->d[__i]); __rv=(__v[0]=='t'||__v[0]=='1')?1:0; } } __rv; })", _al_cur, _idxe);
                            _al_type = TYPE_BOOL;
                        } else {
                            _next = _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); char *__r=_ltng_ds_new(\"\"); if(__ah){ int __i=(int)(%s); if(__i>0) __i--; else if(__i<0) __i=__ah->len+__i; if(__i>=0&&__i<__ah->len) _ltng_ds_set(&__r,_ltng_v_cstr(__ah->d[__i])); } _ltng_arena_push(__r); })", _al_cur, _idxe);
                            _al_type = TYPE_STRING;
                        }
                        free(_idxe);
                        if (_al_cur != _al_ah) free(_al_cur); else _al_cur = NULL;
                        _al_cur = _next;
                        break;
                    } else if (_pk.type == TOKEN_DOT) {
                        int _sd = lexer->current;
                        lexer_next(lexer);
                        Token _mn = lexer_next(lexer);
                        if (token_is_name(_mn) && strcmp(_mn.value, "length") == 0 && lexer_peek(lexer).type != TOKEN_LPAREN) {
                            if (_al_type == TYPE_ARRAY && _al_cur == _al_ah) {
                                char *_next = _ltng_cfmt("(int)(%s__ah->len)", _al_cname);
                                _al_cur = _next;
                                _al_type = TYPE_INT;
                            } else {
                                char *_next = _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); int __l=__ah?__ah->len:0; __l; })", _al_cur);
                                if (_al_cur != _al_ah) free(_al_cur);
                                _al_cur = _next;
                                _al_type = TYPE_INT;
                            }
                            break;
                        } else if (token_is_name(_mn) && (strcmp(_mn.value, "copy") == 0 || strcmp(_mn.value, "slice") == 0) &&
                                   lexer_peek(lexer).type == TOKEN_LPAREN) {
                            lexer_next(lexer);
                            char *_se = NULL; char *_ee = NULL;
                            if (strcmp(_mn.value, "slice") == 0) {
                                _se = (char*)malloc(256); int _se_cap256 = 256; if(_se) _se[0]=0;
                                collect_expression(lexer, table, &_se, &_se_cap256, 1, 1, NULL,NULL,NULL,NULL);
                                if (lexer_peek(lexer).type == TOKEN_COMMA) lexer_next(lexer);
                                _ee = (char*)malloc(256); int _ee_cap256 = 256; if(_ee) _ee[0]=0;
                                collect_expression(lexer, table, &_ee, &_ee_cap256, 1, 0, NULL,NULL,NULL,NULL);
                            }
                            if (lexer_peek(lexer).type == TOKEN_RPAREN) lexer_next(lexer);
                            static int _al_cp = 0; _al_cp++;
                            char *_cpn = _ltng_cfmt("__al_cp%d", _al_cp);
                            char *_cpm = mangle_name_alloc(_cpn); free(_cpn);
                            symbol_table_add(table, _cpm, TYPE_ARRAY);
                            symbol_table_set_array_elem_type(table, _cpm, _al_arr->array_elem_type);
                            int *_d2=NULL; int _dc2=0;
                            if (symbol_table_get_array_dims(table, _al_tmpm, &_d2, &_dc2)) symbol_table_set_array_dims(table, _cpm, _dc2, _d2);
                            ASTNode *_tn = create_node(strcmp(_mn.value,"copy")==0 ? NODE_ARRAY_COPY : NODE_ARRAY_SLICE, _cpm, _al_tmpm);
                            if (strcmp(_mn.value, "slice") == 0) {
                                char *_idx2 = _ltng_cfmt("%s,%s", _se ? _se : "0", _ee ? _ee : "0");
                                free(_tn->array_index); _tn->array_index = _idx2 ? _idx2 : ltng_strdup("0,0");
                            }
                            _tn->var_type = TYPE_ARRAY;
                            _tn->array_elem_type = _al_arr->array_elem_type;
                            _tn->array_elem_count = -1;
                            _tn->is_expr = 1;
                            emit(_tn);
                            free(_se); free(_ee);
                            if (_al_cur != _al_ah) free(_al_cur);
                            char *_new_ah = _ltng_cfmt("_ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap)", _cpm, _cpm, _cpm);
                            if (_al_ah != _al_cur) free(_al_ah);
                            _al_ah = _new_ah;
                            _al_cur = _al_ah;
                            _al_type = TYPE_ARRAY;
                            free(_al_tmpm);
                            _al_tmpm = _cpm;
                            _al_cname = symbol_table_get_cname(table, _al_tmpm);
                            continue;
                        } else if (token_is_name(_mn) && (strcmp(_mn.value,"push")==0||strcmp(_mn.value,"pop")==0||strcmp(_mn.value,"insert")==0||strcmp(_mn.value,"remove")==0||strcmp(_mn.value,"contains")==0||strcmp(_mn.value,"indexof")==0||strcmp(_mn.value,"sort")==0||strcmp(_mn.value,"reverse")==0) && lexer_peek(lexer).type == TOKEN_LPAREN) {
                            /* Array method chain on temp literal - operate on named temp directly */
                            char *_wa = (char*)_al_cname; /* base name */
                            char *_wad = _ltng_cfmt("%s__ah->d", _wa);
                            char *_wal = _ltng_cfmt("%s__ah->len", _wa);
                            char *_wac = _ltng_cfmt("%s__ah->cap", _wa);
                            int _chain_cap = 4096, _cp2 = 0;
                            char *_chain_prefix = (char*)calloc(1, _chain_cap);
                            char *_final_expr = (char*)calloc(1, 4096);
                            int _final_cap = 4096;
                            int _chain_err = 0; int _chain_step = 0;
                            Token _cm = _mn;
                            #define _AL_APP(buf,cap,pos,...) do{ int _an=snprintf(NULL,0,__VA_ARGS__); if(_an>=0){ if((pos)+_an+1>=(cap)){ int _nc=(cap)*2; if(_nc<(pos)+_an+1)_nc=(pos)+_an+1; char *_nb=(char*)realloc((buf),_nc); if(_nb){(buf)=_nb;(cap)=_nc;} } if((pos)+_an+1<(cap)){ snprintf((buf)+(pos),(cap)-(pos),__VA_ARGS__); (pos)+=_an; } } }while(0)
                            #define _AL_SET(buf,cap,...) do { int _sn=snprintf(NULL,0,__VA_ARGS__); if(_sn+1>(*(cap))){ char*_nb=realloc(*(buf),_sn+1); if(_nb){*(buf)=_nb;*(cap)=_sn+1;} } snprintf(*(buf),*(cap),__VA_ARGS__); } while(0)
                            for (;;) {
                                _chain_step++;
                                if (lexer_peek(lexer).type != TOKEN_LPAREN) { _chain_err=1; break; }
                                lexer_next(lexer);
                                if (strcmp(_cm.value,"push")==0) {
                                    char *ae=(char*)malloc(256); int ae_cap256 = 256; if(ae) ae[0]=0; VarType at=collect_expression(lexer,table,&ae,&ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                    if (lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    const char *fmt=(at==TYPE_INT)?"%lld":((at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s");
                                    const char *cast=(at==TYPE_INT)?"(long long)":((at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"");
                                    _AL_APP(_chain_prefix,_chain_cap,_cp2,"char *__apv%d=_ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_push(&%s,&%s,&%s,__apv%d); char *__apr%d=_ltng_retbuf_fmt(\"%%s\",__apv%d); free(__apv%d); ",_chain_step,fmt,cast,ae,_wad,_wal,_wac,_chain_step,_chain_step,_chain_step,_chain_step);
                                    _AL_SET(&_final_expr,&_final_cap,"__apr%d",_chain_step);
                                    result_type=TYPE_STRING; free(ae);
                                } else if (strcmp(_cm.value,"pop")==0) {
                                    if (lexer_peek(lexer).type==TOKEN_RPAREN) { lexer_next(lexer);
                                        _AL_APP(_chain_prefix,_chain_cap,_cp2,"char *__pv%d=_ltng_arr_pop(%s,&%s); ",_chain_step,_wad,_wal);
                                        _AL_SET(&_final_expr,&_final_cap,"__pv%d",_chain_step);
                                    } else {
                                        char *ie=(char*)malloc(256); int ie_cap256 = 256; if(ie) ie[0]=0; collect_expression(lexer,table,&ie,&ie_cap256,1,0,NULL,NULL,NULL,NULL);
                                        if (lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                        _AL_APP(_chain_prefix,_chain_cap,_cp2,"char *__pv%d=_ltng_arr_pop_index(%s,&%s,(int)(%s)); ",_chain_step,_wad,_wal,ie);
                                        _AL_SET(&_final_expr,&_final_cap,"__pv%d",_chain_step); free(ie);
                                    }
                                    result_type=TYPE_STRING;
                                } else if (strcmp(_cm.value,"insert")==0) {
                                    char *ie=(char*)malloc(256); int ie_cap256 = 256; if(ie) ie[0]=0; collect_expression(lexer,table,&ie,&ie_cap256,1,1,NULL,NULL,NULL,NULL);
                                    if (lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                                    char *ae=(char*)malloc(256); int ae_cap256 = 256; if(ae) ae[0]=0; VarType at=collect_expression(lexer,table,&ae,&ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                    if (lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    const char *fmt=(at==TYPE_INT)?"%lld":((at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s");
                                    const char *cast=(at==TYPE_INT)?"(long long)":((at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"");
                                    _AL_APP(_chain_prefix,_chain_cap,_cp2,"char *__aiv%d=_ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_insert(&%s,&%s,&%s,(int)(%s),__aiv%d); char *__air%d=_ltng_retbuf_fmt(\"%%s\",__aiv%d); free(__aiv%d); ",_chain_step,fmt,cast,ae,_wad,_wal,_wac,ie,_chain_step,_chain_step,_chain_step,_chain_step);
                                    _AL_SET(&_final_expr,&_final_cap,"__air%d",_chain_step);
                                    result_type=TYPE_STRING; free(ie); free(ae);
                                } else if (strcmp(_cm.value,"remove")==0) {
                                    char *ie=(char*)malloc(256); int ie_cap256 = 256; if(ie) ie[0]=0; collect_expression(lexer,table,&ie,&ie_cap256,1,0,NULL,NULL,NULL,NULL);
                                    if (lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    _AL_APP(_chain_prefix,_chain_cap,_cp2,"char *__rv%d=_ltng_arr_pop_index(%s,&%s,(int)(%s)); ",_chain_step,_wad,_wal,ie);
                                    _AL_SET(&_final_expr,&_final_cap,"__rv%d",_chain_step);
                                    result_type=TYPE_STRING; free(ie);
                                } else if (strcmp(_cm.value,"contains")==0) {
                                    char *ae=(char*)malloc(256); int ae_cap256 = 256; if(ae) ae[0]=0; VarType at=collect_expression(lexer,table,&ae,&ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                    if (lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    const char *fmt=(at==TYPE_INT)?"%lld":((at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s");
                                    const char *cast=(at==TYPE_INT)?"(long long)":((at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"");
                                    _AL_APP(_chain_prefix,_chain_cap,_cp2,"char *__cv%d=_ltng_ds_fmt(\"%s\",%s(%s)); int __cr%d=_ltng_arr_contains(%s,%s,__cv%d); free(__cv%d); ",_chain_step,fmt,cast,ae,_chain_step,_wad,_wal,_chain_step,_chain_step);
                                    _AL_SET(&_final_expr,&_final_cap,"({ _ltng_retbuf_fmt(\"%%s\", __cr%d?\"true\":\"false\"); })",_chain_step);
                                    result_type=TYPE_STRING; free(ae);
                                } else if (strcmp(_cm.value,"indexof")==0) {
                                    char *ae=(char*)malloc(256); int ae_cap256 = 256; if(ae) ae[0]=0; VarType at=collect_expression(lexer,table,&ae,&ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                    if (lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    const char *fmt=(at==TYPE_INT)?"%lld":((at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s");
                                    const char *cast=(at==TYPE_INT)?"(long long)":((at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"");
                                    _AL_APP(_chain_prefix,_chain_cap,_cp2,"char *__iv%d=_ltng_ds_fmt(\"%s\",%s(%s)); int __ir%d=_ltng_arr_indexof(%s,%s,__iv%d); free(__iv%d); ",_chain_step,fmt,cast,ae,_chain_step,_wad,_wal,_chain_step,_chain_step);
                                    _AL_SET(&_final_expr,&_final_cap,"({ _ltng_retbuf_fmt(\"%%lld\", (long long)__ir%d); })",_chain_step);
                                    result_type=TYPE_STRING; free(ae);
                                } else if (strcmp(_cm.value,"sort")==0) {
                                    if (lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    _AL_APP(_chain_prefix,_chain_cap,_cp2,"_ltng_arr_sort(%s,%s); ",_wad,_wal);
                                    _AL_SET(&_final_expr,&_final_cap,"({ _ltng_retbuf_fmt(\"true\"); })");
                                    result_type=TYPE_STRING;
                                } else if (strcmp(_cm.value,"reverse")==0) {
                                    if (lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    _AL_APP(_chain_prefix,_chain_cap,_cp2,"_ltng_arr_reverse(%s,%s); ",_wad,_wal);
                                    _AL_SET(&_final_expr,&_final_cap,"({ _ltng_retbuf_fmt(\"true\"); })");
                                    result_type=TYPE_STRING;
                                } else { _chain_err=1; break; }
                                /* Check for chained .method() */
                                if (lexer_peek(lexer).type == TOKEN_DOT) {
                                    int _sd2 = lexer->current; lexer_next(lexer);
                                    Token _nm = lexer_peek(lexer);
                                    if ((token_is_name(_nm)) && (strcmp(_nm.value,"push")==0||strcmp(_nm.value,"pop")==0||strcmp(_nm.value,"insert")==0||strcmp(_nm.value,"remove")==0||strcmp(_nm.value,"contains")==0||strcmp(_nm.value,"indexof")==0||strcmp(_nm.value,"sort")==0||strcmp(_nm.value,"reverse")==0||strcmp(_nm.value,"length")==0||strcmp(_nm.value,"copy")==0||strcmp(_nm.value,"slice")==0)) {
                                        lexer_next(lexer); _cm = _nm;
                                        if (strcmp(_cm.value,"length")==0 && lexer_peek(lexer).type!=TOKEN_LPAREN) {
                                            _AL_SET(&_final_expr,&_final_cap,"({ _ltng_retbuf_fmt(\"%%d\", (int)(%s)); })",_wal);
                                            result_type=TYPE_STRING; break;
                                        }
                                        if (strcmp(_cm.value,"copy")==0 || strcmp(_cm.value,"slice")==0) {
                                            /* handle copy/slice as terminal producing new array */
                                            if (lexer_peek(lexer).type==TOKEN_LPAREN) lexer_next(lexer);
                                            char *_se=NULL,*_ee=NULL;
                                            if (strcmp(_cm.value,"slice")==0) {
                                                _se=(char*)malloc(256); int _se_cap256 = 256; if(_se)_se[0]=0; collect_expression(lexer,table,&_se,&_se_cap256,1,1,NULL,NULL,NULL,NULL);
                                                if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                                                _ee=(char*)malloc(256); int _ee_cap256 = 256; if(_ee)_ee[0]=0; collect_expression(lexer,table,&_ee,&_ee_cap256,1,0,NULL,NULL,NULL,NULL);
                                            }
                                            if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                            static int _al_cp2=0; _al_cp2++;
                                            char *_cpn2=_ltng_cfmt("__al_cp%d",_al_cp2); char *_cpm2=mangle_name_alloc(_cpn2); free(_cpn2);
                                            symbol_table_add(table,_cpm2,TYPE_ARRAY); symbol_table_set_array_elem_type(table,_cpm2,_al_arr->array_elem_type); symbol_table_set_array_allowed_types(table,_cpm2,_al_arr->array_allowed_types);
                                            int *_d2=NULL; int _dc2=0; if(symbol_table_get_array_dims(table,_al_tmpm,&_d2,&_dc2)) symbol_table_set_array_dims(table,_cpm2,_dc2,_d2);
                                            ASTNode *_tn2=create_node(strcmp(_cm.value,"copy")==0?NODE_ARRAY_COPY:NODE_ARRAY_SLICE,_cpm2,_al_tmpm);
                                            if(strcmp(_cm.value,"slice")==0){ char *_idx2=_ltng_cfmt("%s,%s",_se?_se:"0",_ee?_ee:"0"); free(_tn2->array_index); _tn2->array_index=_idx2?_idx2:ltng_strdup("0,0"); }
                                            _tn2->var_type=TYPE_ARRAY; _tn2->array_elem_type=_al_arr->array_elem_type; _tn2->array_allowed_types=_al_arr->array_allowed_types; _tn2->array_elem_count=-1; _tn2->is_expr=1; emit(_tn2);
                                            free(_se); free(_ee);
                                            /* return ah pack of new temp */
                                            _AL_SET(&_final_expr,&_final_cap,"_ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap)",_cpm2,_cpm2,_cpm2);
                                            result_type=TYPE_ARRAY;
                                            free(_al_tmpm); _al_tmpm=_cpm2; _al_cname=symbol_table_get_cname(table,_al_tmpm);
                                            /* update working array refs */
                                            free(_wad); free(_wal); free(_wac);
                                            _wad=_ltng_cfmt("%s__ah->d",_al_cname); _wal=_ltng_cfmt("%s__ah->len",_al_cname); _wac=_ltng_cfmt("%s__ah->cap",_al_cname);
                                            /* but we broke out of chain with new array - need to continue outer postfix? we'll just set cur and break */
                                            if(_al_cur!=_al_ah) free(_al_cur);
                                            free(_al_ah);
                                            _al_ah=_ltng_cfmt("%s",_final_expr); _al_cur=_al_ah; _al_type=TYPE_ARRAY;
                                            free(_chain_prefix); free(_final_expr); free(_wad); free(_wal); free(_wac);
                                            #undef _AL_APP
                                            #undef _AL_SET
                                            goto _al_postfix_continue;
                                        }
                                        continue;
                                    }
                                    lexer->current = _sd2;
                                }
                                break;
                            }
                            if (_chain_err) { free(_chain_prefix); free(_final_expr); free(_wad); free(_wal); free(_wac); CE_SNPRINTF_ADD("0"); if (!type_locked) result_type=TYPE_STRING; break; }
                            char *_ce = _ltng_cfmt("({ %s%s; })", _chain_prefix, _final_expr);
                            if(_al_cur!=_al_ah) free(_al_cur);
                            free(_al_ah);
                            _al_cur=_ce; _al_ah=_ltng_cfmt("%s",_ce); _al_type=result_type;
                            free(_chain_prefix); free(_final_expr); free(_wad); free(_wal); free(_wac);
                            #undef _AL_APP
                            #undef _AL_SET
                            break;
                        } else {
                            lexer->current = _sd;
                            break;
                        }
                    } else {
                        break;
                    }
                }
                CE_SNPRINTF_ADD("%s", _al_cur);
                if (!type_locked) result_type = _al_type;
                if (_al_cur != _al_ah) free(_al_cur);
                free(_al_ah);
                free(_al_tmpm);
                free_node_list(_al_arr);
                break;
            }
            case TOKEN_LPAREN:
                pending_numeric_unary = 0;
                if (pending_divmod) {
                    int _w = (result_type == TYPE_FLOAT || result_type == TYPE_NUM) ? (pending_divmod_is_mod ? 4 : 3) : (pending_divmod_is_mod ? 2 : 1);
                    static const char *_wn[] = {"", "_LTNG_NZDIV_LL", "_LTNG_NZMOD_LL", "_LTNG_NZDIV_D", "_LTNG_NZMOD_D"};
                    CE_SNPRINTF_ADD( "(%s(", _wn[_w]);
                    paren_depth++;
                    if (paren_depth < 64) {
                        depth_content_start[paren_depth] = pos;
                        depth_in_str_concat[paren_depth] = (has_string_concat || result_type == TYPE_STRING) ? 1 : 0;
                        depth_divmod_wrap[paren_depth] = _w;
                        depth_divmod_line[paren_depth] = pending_divmod_line;
                        depth_divmod_col[paren_depth] = pending_divmod_col;
                    }
                    pending_divmod = 0; pending_mod_op_pos = -1;
                } else {
                    CE_SNPRINTF_ADD( "(");
                    paren_depth++;
                    if (paren_depth < 64) {
                        depth_content_start[paren_depth] = pos;
                        depth_in_str_concat[paren_depth] = (has_string_concat || result_type == TYPE_STRING) ? 1 : 0;
                        depth_divmod_wrap[paren_depth] = 0;
                    }
                }
                break;
            case TOKEN_RPAREN:
                {
                    int _pgstart = (paren_depth > 0 && paren_depth < 64) ? depth_content_start[paren_depth] - 1 : -1;
                    int _dw = (paren_depth > 0 && paren_depth < 64) ? depth_divmod_wrap[paren_depth] : 0;
                    if (_dw) {
                        CE_SNPRINTF_ADD( ",%d,%d))", depth_divmod_line[paren_depth], depth_divmod_col[paren_depth]);
                    } else {
                        CE_SNPRINTF_ADD( ")");
                    }
                    if (paren_depth > 0) {
                        int _was_str_concat = (paren_depth < 64) ? depth_in_str_concat[paren_depth] : 0;
                        paren_depth--;
                        /* If we were inside a string-concat context at this paren level,
                           restore string context so subsequent outer + operations are treated
                           as string concat, not numeric addition. */
                        if (_was_str_concat && has_string_concat) {
                            if (result_type != TYPE_STRING) {
                                /* The paren subexpr produced a numeric result but is inside
                                   string concat; the overall expression is still string concat. */
                                result_type = TYPE_STRING;
                            }
                        }
                    }
                    /* Postfix on parenthesized array ah-pack expression: (arr_expr)[i], .length, .copy() etc. */
                    if (result_type == TYPE_ARRAY && _pgstart >= 0 && _pgstart < pos) {
                        Token _pgnxt = lexer_peek(lexer);
                        int _pg_is_postfix = 0;
                        if (_pgnxt.type == TOKEN_LBRACKET) _pg_is_postfix = 1;
                        if (_pgnxt.type == TOKEN_DOT) {
                            int _sd = lexer->current; lexer_next(lexer); Token _nm = lexer_peek(lexer);
                            if ((token_is_name(_nm)) &&
                                (strcmp(_nm.value,"length")==0||strcmp(_nm.value,"copy")==0||strcmp(_nm.value,"slice")==0||
                                 strcmp(_nm.value,"push")==0||strcmp(_nm.value,"pop")==0||strcmp(_nm.value,"insert")==0||
                                 strcmp(_nm.value,"remove")==0||strcmp(_nm.value,"contains")==0||strcmp(_nm.value,"indexof")==0||
                                 strcmp(_nm.value,"sort")==0||strcmp(_nm.value,"reverse")==0)) { _pg_is_postfix = 1; }
                            lexer->current = _sd;
                        }
                        if (_pg_is_postfix) {
                            int _pglen = pos - _pgstart;
                            char *_pgexpr = (char*)malloc(_pglen + 1);
                            if (_pgexpr) {
                                memcpy(_pgexpr, out + _pgstart, _pglen); _pgexpr[_pglen] = 0;
                                pos = _pgstart; /* rewind output to before group */
                                static int _pgid = 0; int _pid = _pgid++;
                                char *_ahsrc = _ltng_cfmt("__pgsrc%d", _pid);
                                char *_ah = _ltng_cfmt("__pgah%d", _pid);
                                char *_td = _ltng_cfmt("__pgtd%d", _pid);
                                char *_tl = _ltng_cfmt("__pgtl%d", _pid);
                                char *_tc = _ltng_cfmt("__pgtc%d", _pid);
                                char *_prefix = _ltng_cfmt("char *%s=_ltng_ds_new(%s); _ltng_ah *%s=_ltng_ah_unpack(%s); LtngValue *%s=NULL; int %s=0,%s=0; if(%s){ _ltng_arr_copy(%s->d,&%s,&%s,&%s,%s->len); } ",
                                    _ahsrc, _pgexpr, _ah, _ahsrc, _td, _tl, _tc, _ah, _ah, _td, _tl, _tc, _ah);
                                free(_pgexpr);
                                /* consume postfix chain on _td/_tl/_tc */
                                int _pg_scalar = 0; int _pg_err = 0;
                                char *_pg_final = _ltng_cfmt("_ltng_ah_pack(%s,%s,%s)", _td, _tl, _tc);
                                int _pg_step = 0;
                                for (;;) {
                                    Token _n = lexer_peek(lexer);
                                    if (_n.type == TOKEN_LBRACKET) {
                                        lexer_next(lexer);
                                        char *_ix = (char*)malloc(256); int _ix_cap256 = 256; if(!_ix){_pg_err=1;break;} _ix[0]=0;
                                        collect_expression(lexer, table, &_ix, &_ix_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                        if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer);
                                        free(_pg_final);
                                        _pg_final = _ltng_cfmt("({ int __i=(int)(%s); if(__i>0)__i--; else if(__i<0)__i=%s+__i; (__i>=0&&__i<%s)?_ltng_ds_new(_ltng_v_cstr(%s[__i])):_ltng_ds_new(\"\"); })", _ix, _tl, _tl, _td);
                                        free(_ix); _pg_scalar = 1; result_type = TYPE_STRING; break;
                                    }
                                    if (_n.type == TOKEN_DOT) {
                                        int _sd2 = lexer->current; lexer_next(lexer); Token _m = lexer_peek(lexer);
                                        if (!(token_is_name(_m))) { lexer->current = _sd2; break; }
                                        lexer_next(lexer); /* consume method name */
                                        if (strcmp(_m.value,"length")==0 && lexer_peek(lexer).type != TOKEN_LPAREN) {
                                            free(_pg_final);
                                            _pg_final = _ltng_cfmt("_ltng_retbuf_fmt(\"%%d\", %s)", _tl);
                                            _pg_scalar = 1; result_type = TYPE_STRING; break;
                                        }
                                        if (lexer_peek(lexer).type != TOKEN_LPAREN) { lexer->current = _sd2; break; }
                                        lexer_next(lexer); /* consume ( */
                                        if (strcmp(_m.value,"copy")==0) {
                                            if (lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                            /* copy is no-op on temp, keep as array */
                                            free(_pg_final); _pg_final = _ltng_cfmt("_ltng_ah_pack(%s,%s,%s)", _td, _tl, _tc);
                                            _pg_scalar = 0; result_type = TYPE_ARRAY;
                                        } else if (strcmp(_m.value,"slice")==0) {
                                            char *s0=(char*)malloc(256),*s1=(char*)malloc(256); int s0_cap256 = 256; int s1_cap256 = 256; if(!s0||!s1){free(s0);free(s1);_pg_err=1;break;} s0[0]=0;s1[0]=0;
                                            collect_expression(lexer,table,&s0,&s0_cap256,1,1,NULL,NULL,NULL,NULL);
                                            if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                                            collect_expression(lexer,table,&s1,&s1_cap256,1,0,NULL,NULL,NULL,NULL);
                                            if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                            char *_oldp = _prefix;
                                            _prefix = _ltng_cfmt("%s{ LtngValue *__ns=NULL; int __nl=0,__nc=0; _ltng_arr_slice(%s,%s,(int)(%s),(int)(%s),&__ns,&__nl,&__nc); for(int _i=0;_i<%s;_i++){_ltng_arr_release_v(%s[_i]); if(0)(void)%s[_i].tag;} free(%s); %s=__ns; %s=__nl; %s=__nc; } ", _oldp, _td, _tl, s0, s1, _tl, _td, _td, _td, _td, _tl, _tc);
                                            free(_oldp); free(s0); free(s1);
                                            free(_pg_final); _pg_final = _ltng_cfmt("_ltng_ah_pack(%s,%s,%s)", _td, _tl, _tc);
                                            _pg_scalar = 0; result_type = TYPE_ARRAY;
                                        } else if (strcmp(_m.value,"push")==0) {
                                            char *ae=(char*)malloc(256); int ae_cap256 = 256; if(!ae){_pg_err=1;break;} ae[0]=0; VarType at=collect_expression(lexer,table,&ae,&ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                            if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                            char *_oldp=_prefix; const char *fmt=(at==TYPE_INT)?"%lld":((at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s"); const char *cast=(at==TYPE_INT)?"(long long)":((at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"");
                                            _prefix=_ltng_cfmt("%s{ char *__v=_ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_push(&%s,&%s,&%s,__v); free(__v); } ", _oldp, fmt, cast, ae, _td, _tl, _tc);
                                            free(_oldp); free(ae); free(_pg_final); _pg_final=_ltng_cfmt("_ltng_retbuf_fmt(\"true\")"); _pg_scalar=1; result_type=TYPE_STRING;
                                        } else if (strcmp(_m.value,"pop")==0) {
                                            if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                            char *_oldp=_prefix; _prefix=_ltng_cfmt("%schar *__pv%d=_ltng_arr_pop(%s,&%s); ",_oldp,_pg_step,_td,_tl); free(_oldp);
                                            free(_pg_final); _pg_final=_ltng_cfmt("(__pv%d?__pv%d:_ltng_ds_new(\"\"))",_pg_step,_pg_step); _pg_scalar=1; result_type=TYPE_STRING;
                                        } else if (strcmp(_m.value,"insert")==0) {
                                            char *a1=(char*)malloc(256),*a2=(char*)malloc(256); int a1_cap256 = 256; int a2_cap256 = 256; if(!a1||!a2){free(a1);free(a2);_pg_err=1;break;} a1[0]=0;a2[0]=0;
                                            collect_expression(lexer,table,&a1,&a1_cap256,1,1,NULL,NULL,NULL,NULL);
                                            if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                                            VarType at2=collect_expression(lexer,table,&a2,&a2_cap256,1,0,NULL,NULL,NULL,NULL);
                                            if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                            char *_oldp=_prefix; const char *fmt=(at2==TYPE_INT)?"%lld":((at2==TYPE_FLOAT||at2==TYPE_NUM)?"%g":"%s"); const char *cast=(at2==TYPE_INT)?"(long long)":((at2==TYPE_FLOAT||at2==TYPE_NUM)?"(double)":"");
                                            _prefix=_ltng_cfmt("%s{ char *__v=_ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_insert(&%s,&%s,&%s,(int)(%s),__v); free(__v); } ",_oldp,fmt,cast,a2,_td,_tl,_tc,a1);
                                            free(_oldp); free(a1); free(a2); free(_pg_final); _pg_final=_ltng_cfmt("_ltng_retbuf_fmt(\"true\")"); _pg_scalar=1; result_type=TYPE_STRING;
                                        } else if (strcmp(_m.value,"remove")==0) {
                                            char *a1=(char*)malloc(256); int a1_cap256 = 256; if(!a1){_pg_err=1;break;} a1[0]=0;
                                            collect_expression(lexer,table,&a1,&a1_cap256,1,0,NULL,NULL,NULL,NULL);
                                            if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                            char *_oldp=_prefix; _prefix=_ltng_cfmt("%schar *__rv%d=_ltng_arr_remove(&%s,&%s,(int)(%s)); ",_oldp,_pg_step,_td,_tl,a1);
                                            free(_oldp); free(a1); free(_pg_final); _pg_final=_ltng_cfmt("(__rv%d?__rv%d:_ltng_ds_new(\"\"))",_pg_step,_pg_step); _pg_scalar=1; result_type=TYPE_STRING;
                                        } else if (strcmp(_m.value,"contains")==0||strcmp(_m.value,"indexof")==0) {
                                            char *a1=(char*)malloc(256); int a1_cap256 = 256; if(!a1){_pg_err=1;break;} a1[0]=0;
                                            VarType at1=collect_expression(lexer,table,&a1,&a1_cap256,1,0,NULL,NULL,NULL,NULL);
                                            if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                            char *_oldp=_prefix; const char *fmt=(at1==TYPE_INT)?"%lld":((at1==TYPE_FLOAT||at1==TYPE_NUM)?"%g":"%s"); const char *cast=(at1==TYPE_INT)?"(long long)":((at1==TYPE_FLOAT||at1==TYPE_NUM)?"(double)":"");
                                            if(strcmp(_m.value,"contains")==0){
                                                _prefix=_ltng_cfmt("%schar *__cv%d=_ltng_ds_fmt(\"%s\",%s(%s)); int __cr%d=_ltng_arr_contains(%s,%s,__cv%d); free(__cv%d); ",_oldp,_pg_step,fmt,cast,a1,_pg_step,_td,_tl,_pg_step,_pg_step);
                                                free(_pg_final); _pg_final=_ltng_cfmt("_ltng_retbuf_fmt(\"%%s\",__cr%d?\"true\":\"false\")",_pg_step);
                                            } else {
                                                _prefix=_ltng_cfmt("%schar *__iv%d=_ltng_ds_fmt(\"%s\",%s(%s)); int __ir%d=_ltng_arr_indexof(%s,%s,__iv%d); free(__iv%d); ",_oldp,_pg_step,fmt,cast,a1,_pg_step,_td,_tl,_pg_step,_pg_step);
                                                free(_pg_final); _pg_final=_ltng_cfmt("_ltng_retbuf_fmt(\"%%d\",__ir%d)",_pg_step);
                                            }
                                            free(_oldp); free(a1); _pg_scalar=1; result_type=TYPE_STRING;
                                        } else if (strcmp(_m.value,"sort")==0||strcmp(_m.value,"reverse")==0) {
                                            if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                            char *_oldp=_prefix;
                                            _prefix=_ltng_cfmt("%s_ltng_arr_%s(%s,%s); ",_oldp,_m.value,_td,_tl);
                                            free(_oldp); free(_pg_final); _pg_final=_ltng_cfmt("_ltng_retbuf_fmt(\"true\")"); _pg_scalar=1; result_type=TYPE_STRING;
                                        } else { lexer->current=_sd2; break; }
                                        _pg_step++;
                                        /* after scalar result, no more array chaining */
                                        if (_pg_scalar) break;
                                        continue;
                                    }
                                    break;
                                }
                                if (_pg_err) {
                                    CE_SNPRINTF_ADD("0");
                                    result_type = TYPE_STRING;
                                } else if (_pg_scalar) {
                                    { int _pg_ap = (strstr(_pg_final, "_ltng_ah_pack(") == NULL && strstr(_pg_final, "_ltng_arena_push(") == NULL);
                                    CE_SNPRINTF_ADD(_pg_ap
                                        ? "({ %schar *__pgf=(char*)(%s); for(int _i=0;_i<%s;_i++){_ltng_arr_release_v(%s[_i]); if(0)(void)%s[_i].tag;} free(%s); _ltng_ah_free(%s); free(%s); _ltng_arena_push_once(__pgf); })"
                                        : "({ %schar *__pgf=(char*)(%s); for(int _i=0;_i<%s;_i++){_ltng_arr_release_v(%s[_i]); if(0)(void)%s[_i].tag;} free(%s); _ltng_ah_free(%s); free(%s); __pgf; })", _prefix, _pg_final, _tl, _td, _td, _td, _ah, _ahsrc); }
                                    result_type = TYPE_STRING;
                                } else {
                                    { int _pg_ap = (strstr(_pg_final, "_ltng_ah_pack(") == NULL && strstr(_pg_final, "_ltng_arena_push(") == NULL);
                                    CE_SNPRINTF_ADD(_pg_ap
                                        ? "({ %schar *__pgf=(char*)(%s); for(int _i=0;_i<%s;_i++){_ltng_arr_release_v(%s[_i]); if(0)(void)%s[_i].tag;} free(%s); _ltng_ah_free(%s); free(%s); _ltng_arena_push_once(__pgf); })"
                                        : "({ %schar *__pgf=(char*)(%s); for(int _i=0;_i<%s;_i++){_ltng_arr_release_v(%s[_i]); if(0)(void)%s[_i].tag;} free(%s); _ltng_ah_free(%s); free(%s); __pgf; })", _prefix, _pg_final, _tl, _td, _td, _td, _ah, _ahsrc); }
                                    result_type = TYPE_ARRAY;
                                }
                                free(_prefix); free(_pg_final); free(_ahsrc); free(_ah); free(_td); free(_tl); free(_tc);
                            } else {
                                CE_SNPRINTF_ADD("0"); result_type = TYPE_STRING;
                            }
                        }
                    }
                }
                break;
            case TOKEN_PLUS:
            case TOKEN_MINUS:
            case TOKEN_STAR:
            case TOKEN_SLASH:
            case TOKEN_PERCENT:
                if (result_type == TYPE_BOOL) { result_type = TYPE_INT; arith_consumed_bool = 1; }
                if (result_type == TYPE_STRING) {
                    if (tok.type == TOKEN_PLUS) {
                        /* In string context, + can be string concat or numeric add.
                           Inside parens in a string-concat subexpr, prefer numeric add when
                           both operands look numeric. */
                        int _in_str_sub = (paren_depth > 0 && paren_depth < 64 && depth_in_str_concat[paren_depth]);
                        int _numeric_add = 0;
                        if (_in_str_sub) {
                            Token _rtok = lexer_peek(lexer);
                            int _right_numeric = 0;
                            if (_rtok.type == TOKEN_INT_LIT || _rtok.type == TOKEN_FLOAT_LIT) {
                                _right_numeric = 1;
                            } else if ((_rtok.type == TOKEN_IDENT || token_is_name(_rtok)) && !is_bool_value(_rtok.value)) {
                                char *_rm = mangle_name_alloc(_rtok.value);
                                VarType _rvt = TYPE_NULL;
                                if (symbol_table_has(table, _rm)) _rvt = symbol_table_get(table, _rm);
                                if (_rvt == TYPE_INT || _rvt == TYPE_FLOAT || _rvt == TYPE_NUM || _rvt == TYPE_BOOL) _right_numeric = 1;
                                free(_rm);
                            } else if (_rtok.type == TOKEN_LPAREN) {
                                /* nested subexpr - could be numeric */
                                _right_numeric = 1;
                            }
                            if (_right_numeric) {
                                /* check left side is numeric */
                                int _left_num = 0;
                                if (pos >= 1) {
                                    int _i = pos - 1;
                                    while (_i >= 0 && (out[_i] == ' ' || out[_i] == '\t')) _i--;
                                    if (_i >= 0 && (isdigit((unsigned char)out[_i]) || out[_i] == ')')) _left_num = 1;
                                }
                                if (!_left_num && pos >= 6) {
                                    { char *_tail = (char*)calloc(1,32);
                                    int _tl = pos < 30 ? pos : 30;
                                    if(_tail){ memcpy(_tail, out + pos - _tl, _tl);
                                    if (strstr(_tail, "atoll(") || strstr(_tail, "atof(")) _left_num = 1;
                                    free(_tail); } }
                                }
                                _numeric_add = _left_num;
                            }
                        }
                        if (_numeric_add) {
                            CE_SNPRINTF_ADD( " + ");
                            arithmetic_used = 1;
                            result_type = TYPE_INT;
                        } else {
                            CE_SNPRINTF_ADD( " + ");
                            arithmetic_used = 1;
                            has_string_concat = 1;
                        }
                    } else if (tok.type == TOKEN_STAR) {
                        /* * in string context: string repeat, or numeric multiply inside parens
                           in a string-concat subexpression when left operand is numeric. */
                        int _in_str_sub = (paren_depth > 0 && paren_depth < 64 && depth_in_str_concat[paren_depth]);
                        int _numeric_mul = 0;
                        if (_in_str_sub) {
                            /* Check if this looks like numeric multiply (not string repeat) */
                            /* Peek right operand type */
                            Token _rtok = lexer_peek(lexer);
                            if (_rtok.type == TOKEN_INT_LIT || _rtok.type == TOKEN_FLOAT_LIT) {
                                /* "str" * 3 is string repeat, but (x * 3) where x is numeric is multiply.
                                   Check left side: if buffer ends with a numeric form, it's numeric. */
                                int _left_num = 0;
                                if (pos >= 1) {
                                    /* look for atoll(, atof(, digit, ) as end of numeric expr */
                                    int _i = pos - 1;
                                    while (_i >= 0 && (out[_i] == ' ' || out[_i] == '\t')) _i--;
                                    if (_i >= 0 && (isdigit((unsigned char)out[_i]) || out[_i] == ')')) _left_num = 1;
                                }
                                /* Also check if left side contains atoll/atof at end */
                                if (!_left_num && pos >= 6) {
                                    if (strstr(out + (pos > 20 ? pos - 20 : 0), "atoll(") ||
                                        strstr(out + (pos > 20 ? pos - 20 : 0), "atof(")) _left_num = 1;
                                }
                                /* If left side starts with " in this subexpr context, it's string repeat */
                                if (_left_num) {
                                    /* but verify left side of * in recent buffer isn't a string literal */
                                    int _j = pos - 1;
                                    while (_j >= 0 && out[_j] != '"' && out[_j] != '(' && out[_j] != '+' && out[_j] != '*') _j--;
                                    /* rough heuristic - if we see quote right before in same paren, string repeat */
                                }
                                _numeric_mul = _left_num;
                            } else if ((_rtok.type == TOKEN_IDENT || token_is_name(_rtok)) && !is_bool_value(_rtok.value)) {
                                char *_rm = mangle_name_alloc(_rtok.value);
                                VarType _rvt = TYPE_NULL;
                                if (symbol_table_has(table, _rm)) _rvt = symbol_table_get(table, _rm);
                                int _rn = (_rvt == TYPE_INT || _rvt == TYPE_FLOAT || _rvt == TYPE_NUM || _rvt == TYPE_BOOL);
                                free(_rm);
                                if (_rn) {
                                    /* right is numeric; check if left is also numeric */
                                    int _left_num = 0;
                                    if (pos >= 1) {
                                        int _i = pos - 1;
                                        while (_i >= 0 && (out[_i] == ' ' || out[_i] == '\t')) _i--;
                                        if (_i >= 0 && (out[_i] == ')')) _left_num = 1;
                                        /* check for numeric conversions */
                                    }
                                    if (!_left_num && pos >= 6) {
                                        char *_tail = (char*)calloc(1,32);
                                        int _tl = pos < 30 ? pos : 30;
                                        if(_tail){ memcpy(_tail, out + pos - _tl, _tl);
                                        if (strstr(_tail, "atoll(") || strstr(_tail, "atof(")) _left_num = 1;
                                        free(_tail); }
                                    }
                                    _numeric_mul = _left_num;
                                }
                            }
                        }
                        if (_numeric_mul) {
                            CE_SNPRINTF_ADD( " * ");
                            arithmetic_used = 1;
                            /* stay in numeric subexpr mode - result_type becomes numeric context */
                            result_type = TYPE_INT;
                        } else if (has_dynamic_numeric) {
                            {
                                char *_lhs = ltng_strdup(out ? out : "0");
                                if (_lhs) { SNPRINTF_FULL(out, out_size, "atof(%s)", _lhs); free(_lhs); pos = (int)strlen(out); CE_SYNC(); }
                            }
                            g_force_next_dyn_numeric = 1;
                            CE_SNPRINTF_ADD( " * ");
                            arithmetic_used = 1;
                            result_type = TYPE_INT;
                        } else {
                            CE_SNPRINTF_ADD( " * ");
                            arithmetic_used = 1;
                            has_string_mult = 1;
                        }
                    } else {
                        /* -, /, % are never string operations. */
                        int _in_str_sub = (paren_depth > 0 && paren_depth < 64 && depth_in_str_concat[paren_depth]);
                        if (_in_str_sub) {
                            /* Numeric subexpression inside string-concat context */
                            const char *_ops = tok.type == TOKEN_MINUS ? " - " :
                                tok.type == TOKEN_SLASH ? " / " : " % ";
                            if (tok.type == TOKEN_PERCENT) pending_mod_op_pos = pos;
                            else pending_mod_op_pos = -1;
                            CE_SNPRINTF_ADD( "%s", _ops);
                            arithmetic_used = 1;
                            /* switch to numeric mode for this subexpr */
                            result_type = (tok.type == TOKEN_SLASH || tok.type == TOKEN_PERCENT) ? TYPE_NUM : TYPE_INT;
                            if (tok.type == TOKEN_SLASH || tok.type == TOKEN_PERCENT) {
                                pending_divmod = 1;
                                pending_divmod_is_mod = (tok.type == TOKEN_PERCENT);
                                pending_divmod_line = tok.line;
                                pending_divmod_col = tok.col;
                            } else {
                                pending_divmod = 0;
                            }
                        } else if (has_dynamic_numeric) {
                            /* Dynamic/unknown-typed string-backed numeric (e.g. unknown-elem array access).
                               Coerce left side to number and proceed as numeric arithmetic. */
                            {
                                char *_lhs = ltng_strdup(out ? out : "0");
                                if (_lhs) { SNPRINTF_FULL(out, out_size, "atof(%s)", _lhs); free(_lhs); pos = (int)strlen(out); CE_SYNC(); }
                            }
                            g_force_next_dyn_numeric = 1;
                            const char *_ops = tok.type == TOKEN_MINUS ? " - " :
                                tok.type == TOKEN_SLASH ? " / " : " % ";
                            if (tok.type == TOKEN_PERCENT) pending_mod_op_pos = pos;
                            else pending_mod_op_pos = -1;
                            CE_SNPRINTF_ADD( "%s", _ops);
                            arithmetic_used = 1;
                            result_type = (tok.type == TOKEN_SLASH || tok.type == TOKEN_PERCENT) ? TYPE_NUM : TYPE_INT;
                            if (tok.type == TOKEN_SLASH || tok.type == TOKEN_PERCENT) {
                                pending_divmod = 1;
                                pending_divmod_is_mod = (tok.type == TOKEN_PERCENT);
                                pending_divmod_line = tok.line;
                                pending_divmod_col = tok.col;
                            } else {
                                pending_divmod = 0;
                            }
                        } else {
                            error_state_add(parser_errors, tok.line, tok.col,
                                "Cannot use arithmetic on a string");
                            CE_SNPRINTF_ADD( "0");
                            pending_divmod = 0;
                        }
                    }
                } else {
                    int _dcs = (paren_depth >= 0 && paren_depth < 64) ? depth_content_start[paren_depth] : 0;
                    int _is_unary_pm = (tok.type == TOKEN_MINUS || tok.type == TOKEN_PLUS) &&
                        (pos <= _dcs || (pos > 0 && (out[pos-1]=='(' || out[pos-1]=='[' || out[pos-1]==',' ||
                         out[pos-1]=='=' || out[pos-1]=='?' || out[pos-1]==':' || out[pos-1]=='!' ||
                         out[pos-1]=='<' || out[pos-1]=='>' || out[pos-1]=='&' || out[pos-1]=='|' ||
                         out[pos-1]=='^' || out[pos-1]=='%' || out[pos-1]=='+' || out[pos-1]=='-' ||
                         out[pos-1]=='*' || out[pos-1]=='/')));
                    /* Dynamic/unknown/numeric left side + string literal/plain string-ident right side => string concat.
                     * Narrow case: whole-buffer atof(<expr>) + "literal" or + plain_string_var (no call/index/member suffix).
                     * Avoids wrong numeric concat for dynamic object/call reads (Bug #7). */
                    if (!_is_unary_pm && tok.type == TOKEN_PLUS && !type_locked &&
                        (result_type == TYPE_NULL || result_type == TYPE_NUM || result_type == TYPE_INT || result_type == TYPE_FLOAT)) {
                        Token _rtok2 = lexer_peek(lexer);
                        int _r_is_str_lit = (_rtok2.type == TOKEN_STRING);
                        int _r_is_plain_str_ident = 0;
                        char *_r_str_cname = NULL;
                        if (!_r_is_str_lit && (_rtok2.type == TOKEN_IDENT || token_is_name(_rtok2)) && !is_bool_value(_rtok2.value)) {
                            Token _after = (lexer->current + 1 < lexer->count) ? lexer->tokens[lexer->current + 1] : (Token){TOKEN_EOF,"",0,0};
                            /* Only plain var reference: exclude call/index/member suffixes. */
                            if (_after.type != TOKEN_LPAREN && _after.type != TOKEN_LBRACKET && _after.type != TOKEN_DOT) {
                                char *_rm2 = mangle_name_alloc(_rtok2.value);
                                VarType _rvt2 = symbol_table_has(table, _rm2) ? symbol_table_get(table, _rm2) : TYPE_NULL;
                                if (_rvt2 == TYPE_STRING || _rvt2 == TYPE_CHAR) {
                                    const char *_rcn2 = symbol_table_get_cname(table, _rm2);
                                    _r_str_cname = ltng_strdup((_rcn2 && _rcn2[0]) ? _rcn2 : _rm2);
                                    _r_is_plain_str_ident = (_r_str_cname != NULL);
                                }
                                free(_rm2);
                            }
                        }
                        if ((_r_is_str_lit || _r_is_plain_str_ident) && out && strncmp(out, "atof(", 5) == 0) {
                            int _alen = (int)strlen(out);
                            if (_alen > 6 && out[_alen-1] == ')') {
                                int _d=1, _ok=1;
                                for (int _i=5; _i<_alen; _i++) {
                                    char _c=out[_i];
                                    if (_c=='(') _d++; else if (_c==')') { _d--; if (_d==0 && _i!=_alen-1) { _ok=0; break; } }
                                }
                                if (_ok && _d==0) {
                                    char *_inner = ltng_strdup(out+5);
                                    if (_inner) {
                                        _inner[strlen(_inner)-1] = 0;
                                        char *_new = NULL;
                                        if (_r_is_str_lit) {
                                            Token _s = lexer_next(lexer); /* consume string literal */
                                            char *_esc = obj_key_c_escape(_s.value ? _s.value : "");
                                            _new = _ltng_cfmt("_ltng_concat_dyn(2, %s, \"%s\")", _inner, _esc ? _esc : "");
                                            free(_esc);
                                        } else {
                                            (void)lexer_next(lexer); /* consume plain ident */
                                            _new = _ltng_cfmt("_ltng_concat_dyn(2, %s, %s)", _inner, _r_str_cname ? _r_str_cname : "\"\"");
                                        }
                                        free(_inner);
                                        if (_new) {
                                            free(out);
                                            out = _new;
                                            out_size = (int)strlen(out) + 1;
                                            pos = (int)strlen(out);
                                            CE_SYNC();
                                            arithmetic_used = 1;
                                            has_string_concat = 1;
                                            result_type = TYPE_STRING;
                                            pending_divmod = 0;
                                            pending_numeric_unary = 0;
                                            free(_r_str_cname);
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        free(_r_str_cname);
                    }
                    {
                        const char *_ops;
                        if (_is_unary_pm) {
                            char _up = (tok.type == TOKEN_PLUS) ? '+' : '-';
                            if (pos > 0 && out[pos-1] == _up) { CE_SNPRINTF_ADD(" %c", _up); }
                            else { CE_SNPRINTF_ADD("%c", _up); }
                            if (tok.type == TOKEN_PERCENT) pending_mod_op_pos = pos;
                            else pending_mod_op_pos = -1;
                        } else {
                            _ops = tok.type == TOKEN_PLUS ? " + " :
                                tok.type == TOKEN_MINUS ? " - " :
                                tok.type == TOKEN_STAR ? " * " :
                                tok.type == TOKEN_SLASH ? " / " : " % ";
                            if (tok.type == TOKEN_PERCENT) pending_mod_op_pos = pos;
                            else pending_mod_op_pos = -1;
                            CE_SNPRINTF_ADD( "%s", _ops);
                        }
                    }
                    arithmetic_used = 1;
                    if (!type_locked && result_type == TYPE_BOOL) result_type = TYPE_INT;
                    if (tok.type == TOKEN_SLASH || tok.type == TOKEN_PERCENT) {
                        /* num/decimal division-modulo by default (5/2 => 2.5) */
                        if (!type_locked) result_type = TYPE_NUM;
                        pending_divmod = 1;
                        pending_divmod_is_mod = (tok.type == TOKEN_PERCENT);
                        pending_divmod_line = tok.line;
                        pending_divmod_col = tok.col;
                    } else {
                        pending_divmod = 0;
                    }
                    pending_numeric_unary = _is_unary_pm ? 1 : 0;
                }
                break;
            case TOKEN_AMP_AMP:
            case TOKEN_PIPE_PIPE: {
                Token next_tok = lexer_peek(lexer);
                /* Use logical &&/|| when the left side is a comparison/logical result,
                   or when the right side is not a plain integer value (e.g. a comparison).
                   Reserve bitwise &/| for explicit integer-to-integer contexts. */
                int use_bitwise = 0;
                if (!comparison_or_logical && result_type == TYPE_INT && token_is_int(next_tok, table)) {
                    /* Both sides look like plain ints and left is not a comparison result.
                       Peek further: if next is followed by comparison op, it's logical. */
                    int saved_c = lexer->current;
                    lexer_next(lexer); /* consume next token temporarily */
                    Token after = lexer_peek(lexer);
                    if (after.type == TOKEN_EQ_EQ || after.type == TOKEN_BANG_EQ ||
                        after.type == TOKEN_LT || after.type == TOKEN_GT ||
                        after.type == TOKEN_LT_EQ || after.type == TOKEN_GT_EQ) {
                        use_bitwise = 0; /* right side is a comparison, use logical */
                    } else {
                        use_bitwise = 1;
                    }
                    lexer->current = saved_c;
                }
                if (use_bitwise) {
                    CE_SNPRINTF_ADD( "%s",
                        (tok.type == TOKEN_AMP_AMP) ? " & " : " | ");
                    result_type = TYPE_INT;
                } else {
                    CE_SNPRINTF_ADD( "%s",
                        (tok.type == TOKEN_AMP_AMP) ? " && " : " || ");
                    if(!type_locked){ if(arith_consumed_bool){ result_type = TYPE_INT; arith_consumed_bool = 0; } else result_type = TYPE_BOOL; } else result_type = TYPE_INT;
                }
                comparison_or_logical = 1;
                break;
            }
            case TOKEN_CARET_CARET: {
                /* Bitwise xor: C ^ requires integer operands. Convert any float-emitted
                   NUM operands (atof) in the current expression to integer (atoll). */
                char *_tmp = ltng_strdup(out ? out : "");
                if (_tmp) {
                    size_t _nlen = strlen(_tmp);
                    char *_fixed = (char*)malloc(_nlen * 2 + 16);
                    if (_fixed) {
                        size_t _j = 0;
                        for (size_t _i = 0; _i < _nlen; ) {
                            if (_tmp[_i] == 'a' && _i + 5 <= _nlen && _tmp[_i+1] == 't' && _tmp[_i+2] == 'o' && _tmp[_i+3] == 'f' && _tmp[_i+4] == '(') {
                                memcpy(_fixed + _j, "atoll(", 6); _j += 6; _i += 5;
                            } else {
                                _fixed[_j++] = _tmp[_i++];
                            }
                        }
                        _fixed[_j] = 0;
                        if ((int)_j + 1 > out_size) {
                            int _nc = (int)_j + 256;
                            char *_nb = (char*)realloc(out, _nc);
                            if (_nb) { out = _nb; out_size = _nc; CE_SYNC(); }
                        }
                        memcpy(out, _fixed, _j + 1);
                        pos = (int)_j;
                        free(_fixed);
                    }
                    free(_tmp);
                }
                CE_SNPRINTF_ADD( " ^ ");
                result_type = TYPE_INT;
                comparison_or_logical = 1;
                pending_bitwise_int = 1;
                break;
            }
            case TOKEN_BANG: {
                Token next_tok = lexer_peek(lexer);
                if (token_is_int(next_tok, table)) {
                    CE_SNPRINTF_ADD( "~");
                    result_type = TYPE_INT;
                } else {
                    CE_SNPRINTF_ADD( "!");
                    if(!type_locked){ if(arith_consumed_bool){ result_type = TYPE_INT; arith_consumed_bool = 0; } else result_type = TYPE_BOOL; } else result_type = TYPE_INT;
                }
                comparison_or_logical = 1;
                break;
            }
            case TOKEN_EQ_EQ:   CE_SNPRINTF_ADD( "=="); if(!type_locked){ if(arith_consumed_bool){ result_type = TYPE_INT; arith_consumed_bool = 0; } else result_type = TYPE_BOOL; } else result_type = TYPE_INT; comparison_or_logical = 1; break;
            case TOKEN_BANG_EQ: CE_SNPRINTF_ADD( "!="); if(!type_locked){ if(arith_consumed_bool){ result_type = TYPE_INT; arith_consumed_bool = 0; } else result_type = TYPE_BOOL; } else result_type = TYPE_INT; comparison_or_logical = 1; break;
            case TOKEN_LT:      CE_SNPRINTF_ADD( "<");  if(!type_locked){ if(arith_consumed_bool){ result_type = TYPE_INT; arith_consumed_bool = 0; } else result_type = TYPE_BOOL; } else result_type = TYPE_INT; comparison_or_logical = 1; break;
            case TOKEN_GT:      CE_SNPRINTF_ADD( ">");  if(!type_locked){ if(arith_consumed_bool){ result_type = TYPE_INT; arith_consumed_bool = 0; } else result_type = TYPE_BOOL; } else result_type = TYPE_INT; comparison_or_logical = 1; break;
            case TOKEN_LT_EQ:   CE_SNPRINTF_ADD( "<="); if(!type_locked){ if(arith_consumed_bool){ result_type = TYPE_INT; arith_consumed_bool = 0; } else result_type = TYPE_BOOL; } else result_type = TYPE_INT; comparison_or_logical = 1; break;
            case TOKEN_GT_EQ:   CE_SNPRINTF_ADD( ">="); if(!type_locked){ if(arith_consumed_bool){ result_type = TYPE_INT; arith_consumed_bool = 0; } else result_type = TYPE_BOOL; } else result_type = TYPE_INT; comparison_or_logical = 1; break;
            case TOKEN_RETURN: case TOKEN_BREAK: case TOKEN_CONTINUE: case TOKEN_FUNCTION:
            case TOKEN_SWITCH: case TOKEN_CASE: case TOKEN_DEFAULT:
            case TOKEN_FROM: case TOKEN_TO: case TOKEN_STEP: {
                char *mangled = mangle_name_alloc(tok.value);
                if (!symbol_table_has(table, mangled)) {
                    if (strcmp(tok.value, "null") == 0) {
                        CE_SNPRINTF_ADD("\"null\"");
                        if (!type_locked) result_type = TYPE_NULL;
                    } else {
                        char *errmsg = _ltng_cfmt("Variable '%s' not declared", tok.value);
                        error_state_add(parser_errors, tok.line, tok.col, errmsg ? errmsg : "");
                        free(errmsg);
                        CE_SNPRINTF_ADD( "0");
                    }
                } else {
                    VarType vtype = symbol_table_get(table, mangled);
                    CE_GROW(4096);
                    if (vtype == TYPE_STRING) { CE_SNPRINTF_ADD( "atof(%s)", mangled); if (!type_locked) result_type = TYPE_INT; }
                    else if (vtype == TYPE_INT) CE_SNPRINTF_ADD( "atoll(%s)", mangled);
                    else if (vtype == TYPE_BOOL) CE_SNPRINTF_ADD( "(%s[0]=='t'||%s[0]=='T'||%s[0]=='1'?1:0)", mangled, mangled, mangled);
                    else { CE_SNPRINTF_ADD( "atof(%s)", mangled); if (!type_locked) result_type = TYPE_INT; }
                }
                free(mangled);
                break;
            }
            case TOKEN_COMMA:
                if (!stop_on_comma) {
                    error_state_add(parser_errors, tok.line, tok.col,
                        "Unexpected ',' in expression");
                }
                break;
            default:
                /* Unexpected token in expression context: report instead of silently dropping. */
                if (tok.type != TOKEN_EOF && tok.type != TOKEN_NEWLINE) {
                    char *errmsg = _ltng_cfmt("Unexpected token '%s' in expression", tok.value[0] ? tok.value : "?");
                    error_state_add(parser_errors, tok.line, tok.col, errmsg ? errmsg : "");
                    free(errmsg);
                }
                break;
        }
        CE_GROW(1); if (pos >= out_size - 1) break;
    }
    out[pos] = '\0';
    sanitize_mod_atof(out, out_size);
    /* Convert atof/atof add patterns to runtime _ltng_add_sn for string-producing
       or dynamic/untyped numeric expressions (where + may mean concat at runtime).
       Keep pure statically-typed numeric arithmetic to preserve int/float semantics. */
    if (!has_string_concat && !has_string_mult &&
        (result_type == TYPE_STRING || has_dynamic_numeric)) {
        int _oac_changed = 0;
        int _was_dyn = has_dynamic_numeric;
        while (optimize_add_concat(out, out_size, pos)) {
            /* Dynamic numeric: keep dynamic (runtime will infer num/string/bool). */
            if (_was_dyn || strstr(out, "_ltng_arr_get(") != NULL) result_type = TYPE_NULL;
            else result_type = TYPE_STRING;
            _oac_changed = 1;
        }
        if (_oac_changed) { 
            pos = (int)strlen(out); CE_SYNC();
            if (result_type == TYPE_NULL) {
                /* dynamic add_sn result - keep as NULL (runtime infers dtype) */
                g_expr_sl=sl; g_expr_sc=sc; g_expr_el=el; g_expr_ec=ec;
                if (out_sl) *out_sl = sl;
                if (out_sc) *out_sc = sc;
                if (out_el) *out_el = el;
                if (out_ec) *out_ec = ec;
                if (!type_locked && comparison_or_logical && !arithmetic_used && !arith_consumed_bool && result_type == TYPE_INT) { result_type = TYPE_BOOL; } return result_type;
            }
        }
    }
    /* If the expression contains top-level comparisons or logical operators,
       normalize string subexpressions per-segment and emit proper string
       comparisons (strcmp) instead of treating the whole buffer as one
       string concat/mult expression. */
    {
        int _has_cmp = 0, _d = 0, _in = 0; char _qc = 0;
        for (const char *_p = out; *_p; _p++) {
            if (_in) { if (*_p == '\\' && _p[1]) { _p++; continue; } if (*_p == _qc) _in = 0; continue; }
            if (*_p == '"' || *_p == '\'') { _in = 1; _qc = *_p; continue; }
            if (*_p == '(' || *_p == '{' || *_p == '[') { _d++; continue; }
            if (*_p == ')' || *_p == '}' || *_p == ']') { if (_d > 0) _d--; continue; }
            if (_d == 0) {
                if ((_p[0]=='='&&_p[1]=='=') || (_p[0]=='!'&&_p[1]=='=') ||
                    (_p[0]=='<'&&_p[1]=='=') || (_p[0]=='>'&&_p[1]=='=') ||
                    (_p[0]=='&'&&_p[1]=='&') || (_p[0]=='|'&&_p[1]=='|')) { _has_cmp = 1; break; }
                if (*_p == '<' || *_p == '>') { _has_cmp = 1; break; }
            }
        }
        if (_has_cmp) {
            normalize_mixed_expr(&out, &out_size, array_access_used, table); CE_SYNC();
            result_type = TYPE_INT;
            if (out_sl) *out_sl = sl;
            if (out_sc) *out_sc = sc;
            if (out_el) *out_el = el;
            if (out_ec) *out_ec = ec;
            if (!type_locked && comparison_or_logical && !arithmetic_used && !arith_consumed_bool && result_type == TYPE_INT) { result_type = TYPE_BOOL; } return result_type;
        }
    }
    if (has_string_concat || has_string_mult || array_access_used || (result_type == TYPE_STRING && (strstr(out, "+") != NULL || strstr(out, "*") != NULL))) {
        /* Handle multiplication with higher precedence - split by + at top level first */
        if (strstr(out, "+") != NULL) {
            /* split by + */
            int _pcap = 32;
            char *tmp = ltng_strdup(out ? out : "");
            char **parts = (char**)malloc(_pcap * sizeof(char*));
            char *norm_buf = ltng_strdup("");
            char *split_tmp = ltng_strdup("");
            char **new_parts = (char**)malloc(_pcap * sizeof(char*));
            char *inner_tmp = ltng_strdup("");
            char **cparts = (char**)malloc(_pcap * sizeof(char*));
            char *add_result = ltng_strdup("");
            char *step = ltng_strdup("");
            char *cpart = ltng_strdup("");
            if(!tmp||!parts||!norm_buf||!split_tmp||!new_parts||!inner_tmp||!cparts||!add_result||!step||!cpart){
                for(int _i=0;_i<_pcap;_i++){free(parts[_i]);free(new_parts[_i]);free(cparts[_i]);} free(tmp);free(parts);free(norm_buf);free(split_tmp);free(new_parts);free(inner_tmp);free(cparts);free(add_result);free(step);free(cpart);
            } else {
            for(int _i=0;_i<_pcap;_i++){parts[_i]=ltng_strdup("");new_parts[_i]=ltng_strdup("");cparts[_i]=ltng_strdup("");}
#define ENSURE_PCAP(n) do { while ((n) >= _pcap) { int _nc=_pcap*2; char **_np=(char**)realloc(parts,_nc*sizeof(char*)); char **_nn=(char**)realloc(new_parts,_nc*sizeof(char*)); char **_nc2=(char**)realloc(cparts,_nc*sizeof(char*)); if(!_np||!_nn||!_nc2) break; parts=_np; new_parts=_nn; cparts=_nc2; for(int _j=_pcap;_j<_nc;_j++){parts[_j]=ltng_strdup("");new_parts[_j]=ltng_strdup("");cparts[_j]=ltng_strdup("");} _pcap=_nc; } } while(0)
            int nparts = 0;
            char *start = tmp;
            int depth_paren = 0, depth_bracket = 0, depth_brace = 0;
            int in_str = 0;
            char q = 0;
            for (char *p = tmp; *p; p++) {
                if (in_str) {
                    if (*p == q && (p == tmp || *(p-1) != '\\')) in_str = 0;
                    continue;
                }
                if (*p == '"' || *p == '\'') {
                    in_str = 1; q = (*p == '\'') ? '\'' : *p; continue;
                }
                if (*p == '(') depth_paren++;
                else if (*p == ')') { if (depth_paren>0) depth_paren--; }
                else if (*p == '[') depth_bracket++;
                else if (*p == ']') { if (depth_bracket>0) depth_bracket--; }
                else if (*p == '{') depth_brace++;
                else if (*p == '}') { if (depth_brace>0) depth_brace--; }
                else if (*p == '+' && depth_paren==0 && depth_bracket==0 && depth_brace==0) {
                    *p = 0;
                    char *s = start;
                    while (*s == ' ' || *s == '\t') s++;
                    char *e = s + strlen(s) - 1;
                    while (e >= s && (*e == ' ' || *e == '\t')) { *e = 0; e--; }
                    ENSURE_PCAP(nparts); free(parts[nparts]); parts[nparts] = ltng_strdup(s); nparts++;
                    start = p + 1;
                }
            }
            {
                char *s = start;
                while (*s == ' ' || *s == '\t') s++;
                char *e = s + strlen(s) - 1;
                while (e >= s && (*e == ' ' || *e == '\t')) { *e = 0; e--; }
                free(parts[nparts]); parts[nparts] = ltng_strdup(s); nparts++;
            }
            /* transform each part */
            /* If no actual concatenation at top level (e.g. all '+' inside parens),
               try to normalize by unwrapping outer parens to expose top-level '+'. */
            if (nparts <= 1 && has_string_concat) {
                { char *_t=ltng_strdup(parts[0]); if(_t){free(norm_buf); norm_buf=_t;} }
                /* Unwrap whole-expression paren layers dynamically. Each pass either
                   exposes a top-level '+' (then we split) or strips one wrapping layer,
                   so the number of passes is bounded by the string length - no fixed
                   depth cap that would crash on deeply nested parentheses. */
                int unwrap_limit = (int)strlen(norm_buf);
                if (unwrap_limit < 1) unwrap_limit = 1;
                for (int unwrap_try = 0; unwrap_try < unwrap_limit && nparts <= 1; unwrap_try++) {
                    /* try splitting current norm_buf by top-level '+' first */
                    {
                        { char *_t=ltng_strdup(norm_buf); if(_t){free(split_tmp); split_tmp=_t;} }
                        char *ist2 = split_tmp; int d2p=0,d2b=0,d2br=0,in2=0; char q2c=0; int new_n=0;
                        for (char *pp = split_tmp; *pp; pp++) {
                            if (in2) { if (*pp == q2c && (pp == split_tmp || *(pp-1) != '\\')) in2 = 0; continue; }
                            if (*pp == '"' || *pp == '\'') { in2 = 1; q2c = *pp; continue; }
                            if (*pp == '(') d2p++; else if (*pp == ')') { if (d2p>0) d2p--; }
                            else if (*pp == '[') d2b++; else if (*pp == ']') { if (d2b>0) d2b--; }
                            else if (*pp == '{') d2br++; else if (*pp == '}') { if (d2br>0) d2br--; }
                            else if (*pp == '+' && d2p==0 && d2b==0 && d2br==0) {
                                *pp = 0; char *s2 = ist2; while (*s2==' '||*s2=='\t') s2++;
                                char *e2 = s2 + strlen(s2) - 1; while (e2>=s2 && (*e2==' '||*e2=='\t')) { *e2=0; e2--; }
                                ENSURE_PCAP(new_n); free(new_parts[new_n]); new_parts[new_n]=ltng_strdup(s2); new_n++; ist2 = pp+1;
                            }
                        }
                        { char *s2 = ist2; while (*s2==' '||*s2=='\t') s2++;
                          char *e2 = s2 + strlen(s2) - 1; while (e2>=s2 && (*e2==' '||*e2=='\t')) { *e2=0; e2--; }
                          ENSURE_PCAP(new_n); free(new_parts[new_n]); new_parts[new_n]=ltng_strdup(s2); new_n++; }
                        if (new_n > 1) {
                            for (int pi = 0; pi < new_n && pi < _pcap; pi++) { char *_t=ltng_strdup(new_parts[pi]); if(_t){free(parts[pi]); parts[pi]=_t;} }
                            nparts = new_n;
                            break;
                        }
                    }
                    /* if not splittable, try to unwrap one layer of whole-expression parens */
                    char *nq = norm_buf; while (*nq == ' ' || *nq == '\t') nq++;
                    if (!(nq[0] == '(' && strncmp(nq, "({", 2) != 0)) break;
                    int npd = 0, nins = 0; char nsq = 0; const char *nend = NULL;
                    for (const char *pp = nq; *pp; pp++) {
                        if (nins) { if (*pp == '\\' && pp[1]) { pp++; continue; } if (*pp == nsq) nins = 0; continue; }
                        if (*pp == '"' || *pp == '\'') { nins = 1; nsq = *pp; continue; }
                        if (*pp == '(') npd++; else if (*pp == ')') { npd--; if (npd == 0) { nend = pp; break; } }
                    }
                    if (!nend) break;
                    const char *naft = nend + 1; while (*naft == ' ' || *naft == '\t') naft++;
                    if (*naft != '\0') break; /* doesn't wrap whole expression, can't unwrap */
                    size_t nil = (size_t)(nend - (nq + 1));
                    if (nil >= 2048) nil = 2047;
                    memcpy(inner_tmp, nq + 1, nil); inner_tmp[nil] = 0;
                    { char *_t=ltng_strdup(inner_tmp); if(_t){free(norm_buf); norm_buf=_t;} }
                    { char *_t=ltng_strdup(inner_tmp); if(_t){free(parts[0]); parts[0]=_t;} }
                }
            }
            /* If no actual concatenation (single part), skip wrapping */
            if (nparts <= 1) {
                /* Handle string-multiply of a (possibly nested) string-concat expression: e.g. (a+b)*n, ((a+b)*n + "x")*m */
                if (has_string_concat && has_string_mult) {
                    /* Resolve nested '+' (concat) and '*' (repeat) with correct
                       precedence, handling arbitrary parenthesis depth. */
                    normalize_string_expr(&out, &out_size, array_access_used, table); CE_SYNC();
                    result_type = TYPE_STRING;
                    nparts = -1;
                }
                /* No concatenation needed, keep original expression, or handled above */
            } else if (array_access_used) {
                /* Array elements are string buffers; use the runtime
                   numeric-or-string add so `arr[1] + arr[2]` adds numbers
                   and concatenates strings. */
                /* cparts allocated above */
                for (int i = 0; i < nparts; i++) {
                    const char *part = parts[i];
                    char *unwrapped = (char*)calloc(1,512);
                    int is_num_wrap = 0;
                    {
                        const char *pw = part;
                        while (*pw == ' ' || *pw == '\t') pw++;
                        if (strncmp(pw, "atoi(", 5) == 0 || strncmp(pw, "atof(", 5) == 0 || strncmp(pw, "atoll(", 6) == 0) {
                            int off = (strncmp(pw, "atoll(", 6) == 0) ? 6 : 5;
                            const char *inner = pw + off;
                            const char *start = inner;
                            while (*inner && (isalnum((unsigned char)*inner) || *inner == '_')) inner++;
                            if (*inner == ')' && *(inner+1) == '\0' && inner > start) {
                                int tl = (int)(inner - start);
                                if (tl >= (int)512) tl = (int)512 - 1;
                                memcpy(unwrapped, start, tl);
                                unwrapped[tl] = '\0';
                                is_num_wrap = 1;
                            }
                        }
                    }
                    if (is_num_wrap) {
                        { char *_t=ltng_strdup(unwrapped); if(_t){free(cparts[i]); cparts[i]=_t;} }
                    } else if (!part_is_stringy(part)) {
                        int is_float_expr = (strchr(part, '.') != NULL ||
                            strstr(part, "atof(") != NULL ||
                            strstr(part, "(double)") != NULL ||
                            strstr(part, "_LTNG_NZDIV_D") != NULL ||
                            strstr(part, "_LTNG_NZMOD_D") != NULL ||
                            strstr(part, "_LTNG_FMOD_D") != NULL);
                        { int is_s = (strstr(part,"_ltng_v_cstr(") != NULL);
                          char *_t = NULL;
                          if (is_s)
                              _t = _ltng_cfmt("%s", part); /* already a string */
                          else
                              _t = _ltng_cfmt("({ _ltng_retbuf_fmt(\"%s\",(%s)(%s)); })",
                                 is_float_expr ? "%g" : "%lld",
                                 is_float_expr ? "double" : "long long",
                                 part);
                          if(_t){free(cparts[i]); cparts[i]=_t;} }
                    } else {
                        { char *_t=ltng_strdup(part); if(_t){free(cparts[i]); cparts[i]=_t;} }
                        if (strncmp(cparts[i], "_ltng_ah_pack(", 14) == 0 || (strncmp(cparts[i], "({", 2) == 0 && strstr(cparts[i], "_ltng_ah_pack(") != NULL)) {
                            char *_ah=_ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); char *__r=_ltng_ds_new(\"\"); if(__ah){ for(int _i=0;_i<__ah->len;_i++){ if(_i) _ltng_ds_append(&__r,\", \"); _ltng_ds_append(&__r,_ltng_v_cstr(__ah->d[_i])); } } _ltng_arena_push(__r); })", cparts[i]);
                            if(_ah){free(cparts[i]); cparts[i]=_ah;}
                        } else {
                            { int _ctc=(int)strlen(cparts[i])+1; normalize_string_expr(&cparts[i],&_ctc,array_access_used,table); }
                        }
                    }
                    free(unwrapped);
                }
                { char *_t=ltng_strdup(cparts[0]); if(_t){free(add_result); add_result=_t;} }
                for (int i = 1; i < nparts; i++) {
                    { char *_t=_ltng_cfmt("_ltng_add_sn(%s, %s)", add_result, cparts[i]); if(_t){free(step); step=_t;} }
                    { char *_t=ltng_strdup(step); if(_t){free(add_result); add_result=_t;} }
                }
                { size_t _al=strlen(add_result); CE_GROW((int)_al); memcpy(out, add_result, _al+1); pos=(int)_al; }
                result_type = TYPE_STRING;
            } else {
            /* concatenate: build expression from parts */
{ char *_t=ltng_strdup(""); if(_t){free(add_result); add_result=_t;} }
            /* Detect definite string literal/helper for deterministic concat (Tier 3 lim 12).
               Rule: definite string literal/helper or any typed string/char var => concat.
               All-numeric static parts => numeric add. Remaining dynamic => add_sn. */
            int any_definite_string = 0;
            int all_plain_string_vars = (nparts > 0);
            int any_typed_string = 0;
            for (int _di = 0; _di < nparts; _di++) {
                const char *_dp = parts[_di];
                while (*_dp == ' ' || *_dp == '\t') _dp++;
                if (*_dp == '"') any_definite_string = 1;
                if (strstr(_dp, "_ltng_concat") || strstr(_dp, "_ltng_repeat") ||
                    strstr(_dp, "_ltng_as(") || strstr(_dp, "_ltng_ds_new") ||
                    strstr(_dp, "_ltng_ds_fmt")) any_definite_string = 1;
                /* detect typed string/char idents (including atoll/atof/atoi-wrapped idents) */
                {
                    const char *_sp = _dp;
                    if (strncmp(_sp, "atoi(", 5) == 0) { _sp += 5; }
                    else if (strncmp(_sp, "atof(", 5) == 0) { _sp += 5; }
                    else if (strncmp(_sp, "atoll(", 6) == 0) { _sp += 6; }
                    const char *_si = _sp;
                    while (*_si && (isalnum((unsigned char)*_si) || *_si == '_')) _si++;
                    if (_si > _sp && (*_si == 0 || *_si == ')' || *_si == ' ' || *_si == '\t')) {
                        int _sl = (int)(_si - _sp); if (_sl < 0) _sl = 0;
                        char *_sbuf = (char *)malloc((size_t)_sl + 1);
                        if (_sbuf) {
                            memcpy(_sbuf, _sp, _sl); _sbuf[_sl] = 0;
                            char *_sm = mangle_name_alloc(_sbuf);
                            VarType _svt = TYPE_NULL;
                            if (table && _sm && symbol_table_has(table, _sm)) _svt = symbol_table_get(table, _sm);
                            else if (table && symbol_table_has(table, _sbuf)) _svt = symbol_table_get(table, _sbuf);
                            if (_svt == TYPE_STRING || _svt == TYPE_CHAR) any_typed_string = 1;
                            free(_sm);
                            free(_sbuf);
                        }
                    }
                }
                if (all_plain_string_vars) {
                    if (strncmp(_dp, "atoi(", 5) == 0 || strncmp(_dp, "atof(", 5) == 0 || strncmp(_dp, "atoll(", 6) == 0 ||
                        strstr(_dp, "(") || strstr(_dp, ")") || strstr(_dp, "+") || strstr(_dp, "*")) {
                        all_plain_string_vars = 0;
                    } else {
                        const char *_ie = _dp;
                        while (*_ie && (isalnum((unsigned char)*_ie) || *_ie == '_')) _ie++;
                        while (*_ie == ' ' || *_ie == '\t') _ie++;
                        if (*_ie != 0 || _ie == _dp) { all_plain_string_vars = 0; }
                        else {
                            int _il = (int)(_ie - _dp); if (_il < 0) _il = 0;
                            char *_idbuf = (char *)malloc((size_t)_il + 1);
                            if (_idbuf) {
                                memcpy(_idbuf, _dp, _il); _idbuf[_il] = 0;
                                char *_idm = mangle_name_alloc(_idbuf);
                                int _is_str = 0;
                                if (table && _idm && symbol_table_has(table, _idm)) {
                                    VarType _vt = symbol_table_get(table, _idm);
                                    if (_vt == TYPE_STRING || _vt == TYPE_CHAR) _is_str = 1;
                                } else if (table && symbol_table_has(table, _idbuf)) {
                                    VarType _vt = symbol_table_get(table, _idbuf);
                                    if (_vt == TYPE_STRING || _vt == TYPE_CHAR) _is_str = 1;
                                }
                                free(_idm);
                                free(_idbuf);
                                if (!_is_str) all_plain_string_vars = 0;
                            } else {
                                all_plain_string_vars = 0;
                            }
                        }
                    }
                }
            }
            for (int i = 0; i < nparts; i++) {
                const char *part = parts[i];
                { char *_t=ltng_strdup(""); if(_t){free(cpart); cpart=_t;} }
                /* In string concatenation, atof/atoi/atoll(ident) wrappers came from
                   numeric-context emission of variables/params; use the original char
                   buffer so string values are preserved (e.g. untyped params). */
                char *unwrapped = (char*)calloc(1,512);
                int is_num_wrap = 0;
                {
                    const char *pw = part;
                    while (*pw == ' ' || *pw == '\t') pw++;
                    if (strncmp(pw, "atoi(", 5) == 0 || strncmp(pw, "atof(", 5) == 0 || strncmp(pw, "atoll(", 6) == 0) {
                        int off = (strncmp(pw, "atoll(", 6) == 0) ? 6 : 5;
                        const char *inner = pw + off;
                        const char *start = inner;
                        while (*inner && (isalnum((unsigned char)*inner) || *inner == '_')) inner++;
                        if (*inner == ')' && *(inner+1) == '\0' && inner > start) {
                            int tl = (int)(inner - start);
                            if (tl >= (int)512) tl = (int)512 - 1;
                            memcpy(unwrapped, start, tl);
                            unwrapped[tl] = '\0';
                            is_num_wrap = 1;
                        }
                    }
                }
                if (is_num_wrap) {
                    /* Concat when any string-typed part is present; raw numeric buffer is fine. */
                    { char *_t=ltng_strdup(unwrapped); if(_t){free(cpart); cpart=_t;} }
                } else if (!part_is_stringy(part)) {
                    int is_float_expr = (strchr(part, '.') != NULL ||
                        strstr(part, "atof(") != NULL ||
                        strstr(part, "(double)") != NULL ||
                        strstr(part, "_LTNG_NZDIV_D") != NULL ||
                        strstr(part, "_LTNG_NZMOD_D") != NULL ||
                        strstr(part, "_LTNG_FMOD_D") != NULL);
                    { int is_s = (strstr(part,"_ltng_v_cstr(") != NULL);
                      char *_t = NULL;
                      if (is_s)
                          _t = _ltng_cfmt("%s", part); /* already a string */
                      else
                          _t = _ltng_cfmt("({ _ltng_retbuf_fmt(\"%s\",(%s)(%s)); })",
                             is_float_expr ? "%g" : "%lld",
                             is_float_expr ? "double" : "long long",
                             part);
                      if(_t){free(cpart); cpart=_t;} }
                } else {
                    { char *_t=ltng_strdup(part); if(_t){free(cpart); cpart=_t;} }
                    if (strncmp(cpart, "_ltng_ah_pack(", 14) == 0 || (strncmp(cpart, "({", 2) == 0 && strstr(cpart, "_ltng_ah_pack(") != NULL)) {
                        char *_ah=_ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); char *__r=_ltng_ds_new(\"\"); if(__ah){ for(int _i=0;_i<__ah->len;_i++){ if(_i) _ltng_ds_append(&__r,\", \"); _ltng_ds_append(&__r,_ltng_v_cstr(__ah->d[_i])); } } _ltng_arena_push(__r); })", cpart);
                        if(_ah){free(cpart); cpart=_ah;}
                    } else {
                        { int _ctc=(int)strlen(cpart)+1; normalize_string_expr(&cpart,&_ctc,array_access_used,table); }
                    }
                }
                free(unwrapped);
                if (i == 0) {
                    { char *_t=ltng_strdup(cpart); if(_t){free(add_result); add_result=_t;} }
                } else {
                    if (any_definite_string || all_plain_string_vars || any_typed_string) {
                        { char *_t=_ltng_cfmt("_ltng_concat_dyn(2, %s, %s)", add_result, cpart); if(_t){free(step); step=_t;} }
                    } else {
                        /* No definite string literal/helper: keep runtime numeric-add/concat behavior. */
                        { char *_t=_ltng_cfmt("_ltng_add_sn(%s, %s)", add_result, cpart); if(_t){free(step); step=_t;} }
                    }
                    { char *_t=ltng_strdup(step); if(_t){free(add_result); add_result=_t;} }
                }
            }
            { size_t _al=strlen(add_result); CE_GROW((int)_al); memcpy(out, add_result, _al+1); pos=(int)_al; }
            result_type = TYPE_STRING;
            }
            for(int _i=0;_i<_pcap;_i++){free(parts[_i]);free(new_parts[_i]);free(cparts[_i]);} free(tmp);free(parts);free(norm_buf);free(split_tmp);free(new_parts);free(inner_tmp);free(cparts);free(add_result);free(step);free(cpart);
            }
        } else if (strstr(out, "*") != NULL && result_type != TYPE_INT && result_type != TYPE_FLOAT && result_type != TYPE_NUM) {
            /* Use normalize_string_expr for general multiply expressions
               (including nested/chained repeats like (("a"*2)*2)*2). */
            normalize_string_expr(&out, &out_size, array_access_used, table); CE_SYNC();
            result_type = TYPE_STRING;
        }
    }
    if (has_dynamic_numeric && (result_type == TYPE_INT || result_type == TYPE_FLOAT)) result_type = TYPE_NUM;
    g_expr_sl=sl; g_expr_sc=sc; g_expr_el=el; g_expr_ec=ec;
    if (out_sl) *out_sl = sl;
    if (out_sc) *out_sc = sc;
    if (out_el) *out_el = el;
    if (out_ec) *out_ec = ec;
    if (!type_locked && comparison_or_logical && !arithmetic_used && !arith_consumed_bool && result_type == TYPE_INT) { result_type = TYPE_BOOL; } return result_type;
}

const char *var_type_name(VarType t) {
    switch (t) {
        case TYPE_INT: return "int";
        case TYPE_FLOAT: return "float";
        case TYPE_NUM: return "num";
        case TYPE_STRING: return "string";
        case TYPE_CHAR: return "char";
        case TYPE_BOOL: return "bool";
        case TYPE_OBJECT: return "object";
        case TYPE_ARRAY: return "array";
        case TYPE_NULL: return "null";
        case TYPE_VOID: return "void";
    }
    return "string";
}

/* Infer a VarType from a textual expression without leaking parser diagnostics
   into the enclosing interpolation. Used by `$[typeof(...)]` for array elements
   and call results, which need the same typing rules as direct `typeof(...)`. */
VarType infer_expression_text_type(const char *expr, SymbolTable *table) {
    size_t blen = strlen(expr ? expr : "") + 3;
    char *buf = (char*)malloc(blen);
    if (!buf) return TYPE_NULL;
    snprintf(buf, blen, "%s\n", expr ? expr : "");
    Lexer lexer;
    lexer_init(&lexer, buf);
    ErrorState tmp_errors;
    memset(&tmp_errors, 0, sizeof(tmp_errors));
    tmp_errors.filename = strdup("<typeof>");
    lexer_tokenize(&lexer, &tmp_errors);

    ErrorState *saved = parser_errors;
    parser_errors = &tmp_errors;
    char *scratch = (char*)malloc(256); int scratch_cap256 = 256;
    VarType type = scratch ? collect_expression(&lexer, table, &scratch, &scratch_cap256,
                                       1, 0, NULL, NULL, NULL, NULL) : TYPE_NULL;
    parser_errors = saved;
    lexer_free(&lexer);
    free(tmp_errors.filename);
    free(scratch);
    free(buf);
    return type;
}

void append_resolved_text(char **resolved, int *rlen, int *rcap, const char *text) {
    if (!resolved || !*resolved || !rlen || !rcap || !text) return;
    int need = (int)strlen(text);
    if (*rlen + need + 1 > *rcap) {
        int nc = *rcap;
        while (*rlen + need + 1 > nc) nc = nc ? nc * 2 : 256;
        char *nr = (char*)realloc(*resolved, (size_t)nc);
        if (!nr) return;
        *resolved = nr; *rcap = nc;
    }
    memcpy(*resolved + *rlen, text, (size_t)need + 1);
    *rlen += need;
}

/* Resolve the inner text of a `$[typeof(...)]` interpolation. Returns 1 when
   handled (including conversion helpers, calls, array elements, and plain vars). */
int resolve_typeof_interpolation(const char *vname, SymbolTable *table,
                                        int line, int col, char **resolved, int *rlen, int *rcap) {
    int vlen = (int)strlen(vname);
    if (strncmp(vname, "typeof(", 7) != 0 || vlen < 8 || vname[vlen - 1] != ')') return 0;

    int ilen = vlen - 8;
    char *inner = (char*)malloc((size_t)ilen + 1);
    if (!inner) return 0;
    memcpy(inner, vname + 7, (size_t)ilen);
    inner[ilen] = '\0';

    /* Conversion calls: only fast-path when the call is the entire inner expression. */
    {
        int _conv_prefix = 0; const char *_conv_tname = NULL; const char *_conv_cname = NULL;
        if (strncmp(inner, "toint(", 6) == 0)      { _conv_prefix = 6; _conv_tname = "int";    _conv_cname = "toint"; }
        else if (strncmp(inner, "int(", 4) == 0)    { _conv_prefix = 4; _conv_tname = "int";    _conv_cname = "int"; }
        else if (strncmp(inner, "tofloat(", 8) == 0){ _conv_prefix = 8; _conv_tname = "float";  _conv_cname = "tofloat"; }
        else if (strncmp(inner, "float(", 6) == 0)  { _conv_prefix = 6; _conv_tname = "float";  _conv_cname = "float"; }
        else if (strncmp(inner, "tostring(", 9) == 0){ _conv_prefix = 9; _conv_tname = "string"; _conv_cname = "tostring"; }
        else if (strncmp(inner, "string(", 7) == 0) { _conv_prefix = 7; _conv_tname = "string"; _conv_cname = "string"; }
        else if (strncmp(inner, "tochar(", 7) == 0)  { _conv_prefix = 7; _conv_tname = "char";   _conv_cname = "tochar"; }
        else if (strncmp(inner, "char(", 5) == 0)    { _conv_prefix = 5; _conv_tname = "char";   _conv_cname = "char"; }
        else if (strncmp(inner, "tobool(", 7) == 0)  { _conv_prefix = 7; _conv_tname = "bool";   _conv_cname = "tobool"; }
        else if (strncmp(inner, "bool(", 5) == 0)    { _conv_prefix = 5; _conv_tname = "bool";   _conv_cname = "bool"; }
        if (_conv_prefix > 0) {
            /* Check if the conversion call spans the entire inner expression */
            int _d = 0, _end = -1, _il = (int)strlen(inner), _inq = 0; char _qc = 0;
            for (int _i = _conv_prefix - 1; _i < _il; _i++) {
                char _ch = inner[_i];
                if (_inq) { if (_ch == '\\' && _i + 1 < _il) { _i++; continue; } if (_ch == _qc) _inq = 0; continue; }
                if (_ch == '"' || _ch == '\'') { _inq = 1; _qc = _ch; continue; }
                if (_ch == '(') _d++;
                else if (_ch == ')') { _d--; if (_d == 0) { _end = _i; break; } }
            }
            if (_end == _il - 1) {
                /* Sole conversion call: validate invalid literal numeric strings for toint/tofloat */
                if (strcmp(_conv_tname, "int") == 0 || strcmp(_conv_tname, "float") == 0) {
                    if (_il > _conv_prefix + 2 && inner[_conv_prefix] == '"' && inner[_il - 2] == '"') {
                        int sl = _il - _conv_prefix - 3;
                        char *sv = (char*)malloc((size_t)sl + 1);
                        if (sv) {
                            memcpy(sv, inner + _conv_prefix + 1, (size_t)sl); sv[sl] = '\0';
                            int ok = 0, k = 0; if (sv[k]=='+'||sv[k]=='-') k++; int digits=0,dot=0,valid=1;
                            for (; sv[k]; k++) { if (isdigit((unsigned char)sv[k])) digits=1; else if (sv[k]=='.'&&!dot) dot=1; else {valid=0;break;} }
                            if (valid && digits) ok = 1;
                            if (!ok) {
                                char *msg = _ltng_cfmt("Invalid conversion: cannot convert \"%s\" with %s", sv, _conv_cname);
                                error_state_add(parser_errors, line, col, msg ? msg : "");
                                free(msg);
                            }
                            free(sv);
                        }
                    }
                }
                append_resolved_text(resolved, rlen, rcap, _conv_tname); free(inner); return 1;
            }
            /* Part of a larger expression: infer from full expression */
            VarType t = infer_expression_text_type(inner, table);
            append_resolved_text(resolved, rlen, rcap, var_type_name(t == TYPE_NULL ? TYPE_STRING : t));
            free(inner); return 1;
        }
    }

    const char *p2 = inner;
    while (*p2 && (isalnum((unsigned char)*p2) || *p2 == '_')) p2++;
    if (p2 > inner && *p2 == '(') {
        int flen = (int)(p2 - inner);
        char *fname = (char*)malloc((size_t)flen + 1);
        if (fname) {
            memcpy(fname, inner, (size_t)flen);
            fname[flen] = '\0';
            if (find_function_ast_by_name(fname) || is_callable_ident(table, fname) ||
                is_function_name_scoped(table, fname)) {
                VarType t = infer_expression_text_type(inner, table);
                append_resolved_text(resolved, rlen, rcap, var_type_name(t == TYPE_NULL ? TYPE_STRING : t));
            } else {
                append_resolved_text(resolved, rlen, rcap, "string");
            }
            free(fname);
        } else {
            append_resolved_text(resolved, rlen, rcap, "string");
        }
        free(inner); return 1;
    }

    if (strchr(inner, '[')) {
        VarType t = infer_expression_text_type(inner, table);
        append_resolved_text(resolved, rlen, rcap, var_type_name(t == TYPE_NULL ? TYPE_STRING : t));
        free(inner); return 1;
    }

    const char *q = inner;
    while (strncmp(q, "typeof(", 7) == 0) {
        int nl = (int)strlen(q);
        if (nl < 8 || q[nl - 1] != ')') break;
        int slen = nl - 8;
        char *stripped = (char*)malloc((size_t)slen + 1);
        if (!stripped) break;
        memcpy(stripped, q + 7, (size_t)slen);
        stripped[slen] = '\0';
        free(inner);
        inner = stripped;
        q = inner;
    }
    if (q != inner || strncmp(inner, "typeof(", 7) == 0) {
        append_resolved_text(resolved, rlen, rcap, "string");
        free(inner); return 1;
    }

    {
        const char *dot = strchr(inner, '.');
        if (dot) {
            int blen = (int)(dot - inner);
            char *base = (char*)malloc((size_t)blen + 1);
            const char *field = dot + 1;
            int simple_member = 0;
            if (base && blen > 0 && *field != '\0' && !strchr(field, '.')) {
                int base_ok = 1, field_ok = 1;
                if (!(isalpha((unsigned char)inner[0]) || inner[0] == '_')) base_ok = 0;
                for (int bi = 0; base_ok && bi < blen; bi++) {
                    if (!(isalnum((unsigned char)inner[bi]) || inner[bi] == '_')) base_ok = 0;
                }
                if (!(isalpha((unsigned char)field[0]) || field[0] == '_')) field_ok = 0;
                for (const char *fp = field; field_ok && *fp; fp++) {
                    if (!(isalnum((unsigned char)*fp) || *fp == '_')) field_ok = 0;
                }
                simple_member = base_ok && field_ok;
            }
            if (simple_member) {
                memcpy(base, inner, (size_t)blen);
                base[blen] = '\0';
                char *mvbase = mangle_name_alloc(base);
                free(base);
                base = NULL;
                if (!symbol_table_has(table, mvbase)) {
                    char *errmsg = _ltng_cfmt("Variable '%s' not declared (used in typeof)", inner);
                    error_state_add(parser_errors, line, col, errmsg ? errmsg : "");
                    free(errmsg);
                    free(mvbase);
                    free(inner);
                    return 1;
                }
                VarType ftype = TYPE_STRING;
                ObjSchema *osc = obj_lookup(mvbase);
                if (!osc) {
                    const char *cname = symbol_table_get_cname(table, mvbase);
                    if (cname) osc = obj_lookup(cname);
                }
                if (osc) {
                    for (int oi = 0; oi < osc->count; oi++) {
                        if (strcmp(osc->fields[oi].name, field) == 0) { ftype = osc->fields[oi].type; break; }
                    }
                }
                append_resolved_text(resolved, rlen, rcap, var_type_name(ftype));
                free(mvbase);
                free(inner);
                return 1;
            }
            free(base);
            VarType t = infer_expression_text_type(inner, table);
            append_resolved_text(resolved, rlen, rcap, var_type_name(t == TYPE_NULL ? TYPE_STRING : t));
            free(inner);
            return 1;
        }
    }

    {
        int simple_ident = 0;
        if (is_bool_value(inner) || is_type_keyword(inner)) simple_ident = 1;
        else if (isalpha((unsigned char)inner[0]) || inner[0] == '_') {
            simple_ident = 1;
            for (const char *cp = inner; *cp; cp++) {
                if (!(isalnum((unsigned char)*cp) || *cp == '_')) { simple_ident = 0; break; }
            }
        }
        if (simple_ident) {
            char *mvname = mangle_name_alloc(inner);
            if (!symbol_table_has(table, mvname) && !is_type_keyword(inner) && !is_bool_value(inner)) {
                char *errmsg = _ltng_cfmt("Variable '%s' not declared (used in typeof)", inner);
                error_state_add(parser_errors, line, col, errmsg ? errmsg : "");
                free(errmsg);
            } else if (symbol_table_has(table, mvname)) {
                append_resolved_text(resolved, rlen, rcap,
                    var_type_name(effective_param_default_type(inner, symbol_table_get(table, mvname))));
            } else if (is_bool_value(inner)) {
                append_resolved_text(resolved, rlen, rcap, "bool");
            } else {
                append_resolved_text(resolved, rlen, rcap, inner);
            }
            free(mvname);
            free(inner);
            return 1;
        }
    }

    {
        VarType t = infer_expression_text_type(inner, table);
        append_resolved_text(resolved, rlen, rcap, var_type_name(t == TYPE_NULL ? TYPE_STRING : t));
    }
    free(inner);
    return 1;
}

void resolve_string_interpolation(Token *tok, SymbolTable *table, int line, int col) {
    if (tok->type != TOKEN_STRING) return;
    if (!strchr(tok->value, '{')) return;

    size_t res_cap = 256;
    char *resolved = (char*)malloc(res_cap);
    if (!resolved) return;
    size_t rlen = 0;
    #define RES_ENSURE(n) do { size_t _need = rlen + (size_t)(n) + 1; if (_need > res_cap) { while (res_cap < _need) res_cap *= 2; char *_nr = (char*)realloc(resolved, res_cap); if (!_nr) { free(resolved); return; } resolved = _nr; } } while(0)
    for (const char *sp = tok->value; *sp; sp++) {
        if (*sp == '\\' && sp[1] == '{' && sp[2] == '(') {
            RES_ENSURE(2);
            resolved[rlen++] = '{';
            resolved[rlen++] = '(';
            sp += 2;
            continue;
        }
        if (*sp == '{' && sp[1] == '(') {
            const char *vstart = sp + 2;
            const char *end = ltng_interp_end(vstart);
            if (end) {
                sp = end;
                int vlen = (int)(sp - vstart);
                char *vname = (char*)malloc((size_t)vlen + 1);
                if (!vname) { sp++; continue; }
                memcpy(vname, vstart, (size_t)vlen);
                vname[vlen] = '\0';
                {
                    int _rlen_i = (int)rlen;
                    int _rcap_i = (int)res_cap;
                    if (resolve_typeof_interpolation(vname, table, line, col, &resolved, &_rlen_i, &_rcap_i)) {
                        rlen = (size_t)_rlen_i;
                        res_cap = (size_t)_rcap_i;
                        /* skip generic variable/expression validation below */
                    } else {
                    rlen = (size_t)_rlen_i;
                    res_cap = (size_t)_rcap_i;
                    int is_expr = 0;
                    for (const char *c = vname; *c; c++) {
                        if (*c == '+' || *c == '-' || *c == '*' || *c == '/' || *c == '%' ||
                            *c == '(' || *c == ')' || *c == '<' || *c == '>' ||
                            *c == '&' || *c == '|' || *c == '^' || *c == '!' ||
                            *c == '[' || *c == ']' ||
                            *c == ' ' || *c == '.') {
                            is_expr = 1;
                            break;
                        }
                    }
                    if (!is_expr) {
                        char *mvname = mangle_name_alloc(vname);
                        if (!symbol_table_has(table, mvname) && !is_type_keyword(vname) && !is_bool_value(vname)) {
                            char *errmsg = _ltng_cfmt("Variable '%s' not declared (used in string interpolation)", vname);
                            error_state_add(parser_errors, line, col, errmsg ? errmsg : "");
                            free(errmsg);
                        }
                        free(mvname);
                        int voff = (int)(vstart - 2 - tok->value);
                        int vtotal = (int)(sp - (vstart - 2) + 2);
                        for (int ci = voff; ci < voff + vtotal; ci++) {
                            RES_ENSURE(1);
                            resolved[rlen++] = tok->value[ci];
                        }
                    } else {
                        int folded = 0;
                        const char *conv_name = NULL; int prefix = 0;
                        if (strncmp(vname, "toint(", 6) == 0) { conv_name = "toint"; prefix = 6; }
                        else if (strncmp(vname, "int(", 4) == 0) { conv_name = "toint"; prefix = 4; }
                        else if (strncmp(vname, "tofloat(", 8) == 0) { conv_name = "tofloat"; prefix = 8; }
                        else if (strncmp(vname, "float(", 6) == 0) { conv_name = "tofloat"; prefix = 6; }
                        else if (strncmp(vname, "tostring(", 9) == 0) { conv_name = "tostring"; prefix = 9; }
                        else if (strncmp(vname, "string(", 7) == 0) { conv_name = "tostring"; prefix = 7; }
                        else if (strncmp(vname, "tobool(", 7) == 0) { conv_name = "tobool"; prefix = 7; }
                        else if (strncmp(vname, "bool(", 5) == 0) { conv_name = "tobool"; prefix = 5; }
                        else if (strncmp(vname, "tochar(", 7) == 0) { conv_name = "tochar"; prefix = 7; }
                        else if (strncmp(vname, "char(", 5) == 0) { conv_name = "tochar"; prefix = 5; }
                        if (conv_name && vname[vlen - 1] == ')') {
                            int ilen = vlen - prefix - 1; if (ilen < 0) ilen = 0;
                            char *inner = (char*)malloc((size_t)ilen + 1);
                            if (inner) {
                                memcpy(inner, vname + prefix, (size_t)ilen); inner[ilen] = '\0';
                                while (ilen > 0 && (inner[ilen-1] == ' ' || inner[ilen-1] == '\t')) ilen--;
                                inner[ilen] = '\0';
                                int is_str_lit = (ilen >= 2 && inner[0] == '"' && inner[ilen-1] == '"');
                                int is_num_lit = 0, has_dot = 0;
                                if (!is_str_lit && ilen > 0) {
                                    const char *p2n = inner; if (*p2n=='+'||*p2n=='-') p2n++;
                                    int d=0,v=1; for(;*p2n;p2n++){ if(isdigit((unsigned char)*p2n)) d=1; else if(*p2n=='.'&&!has_dot) has_dot=1; else {v=0;break;} } if(d&&v) is_num_lit=1;
                                }
                                int is_bool_lit = (!is_str_lit && !is_num_lit && (strcmp(inner,"true")==0||strcmp(inner,"false")==0||strcmp(inner,"t")==0||strcmp(inner,"f")==0));
                                if (strcmp(conv_name, "toint") == 0) {
                                    if (is_str_lit) {
                                        for (int i=1;i<ilen-1;i++) { RES_ENSURE(1); resolved[rlen++]=inner[i]; }
                                        resolved[rlen]='\0'; folded=1;
                                    } else if (is_num_lit) {
                                        int n = snprintf(NULL,0,"%s", inner);
                                        RES_ENSURE(n); rlen += (size_t)snprintf(resolved + rlen, res_cap - rlen, "%s", inner); folded=1;
                                    }
                                } else if (strcmp(conv_name, "tofloat") == 0) {
                                    if (is_str_lit) {
                                        int cpos2=0; char *sval = (char*)malloc((size_t)ilen + 1);
                                        if (sval) { for (int i=1;i<ilen-1;i++){ if(inner[i]=='\\' && i+1<ilen-1) sval[cpos2++]=inner[++i]; else sval[cpos2++]=inner[i]; } sval[cpos2]='\0';
                                            int n = snprintf(NULL,0,"%g", atof(sval)); RES_ENSURE(n); rlen += (size_t)snprintf(resolved + rlen, res_cap - rlen, "%g", atof(sval)); folded=1; free(sval);
                                        }
                                    } else if (is_num_lit) {
                                        int n = snprintf(NULL,0,"%g", atof(inner)); RES_ENSURE(n); rlen += (size_t)snprintf(resolved + rlen, res_cap - rlen, "%g", atof(inner)); folded=1;
                                    }
                                } else if (strcmp(conv_name, "tostring") == 0) {
                                    if (is_str_lit) {
                                        for (int i=1;i<ilen-1;i++) { RES_ENSURE(1); resolved[rlen++]=inner[i]; }
                                        resolved[rlen]='\0'; folded=1;
                                    } else if (ilen==4 && memcmp(inner,"true",4)==0) { RES_ENSURE(4); memcpy(resolved+rlen,"true",4); rlen+=4; resolved[rlen]='\0'; folded=1; }
                                    else if (ilen==5 && memcmp(inner,"false",5)==0) { RES_ENSURE(5); memcpy(resolved+rlen,"false",5); rlen+=5; resolved[rlen]='\0'; folded=1; }
                                    else if (ilen==1 && inner[0]=='t') { RES_ENSURE(4); memcpy(resolved+rlen,"true",4); rlen+=4; resolved[rlen]='\0'; folded=1; }
                                    else if (ilen==1 && inner[0]=='f') { RES_ENSURE(5); memcpy(resolved+rlen,"false",5); rlen+=5; resolved[rlen]='\0'; folded=1; }
                                    else if (is_num_lit) { int n = snprintf(NULL,0,"%s", inner); RES_ENSURE(n); rlen += (size_t)snprintf(resolved + rlen, res_cap - rlen, "%s", inner); folded=1; }
                                } else if (strcmp(conv_name, "tobool") == 0) {
                                    if (is_num_lit) { const char *bv = (atof(inner)!=0.0)?"true":"false"; int n=(int)strlen(bv); RES_ENSURE(n); memcpy(resolved+rlen,bv,(size_t)n); rlen+=(size_t)n; resolved[rlen]='\0'; folded=1; }
                                    else if (is_bool_lit) { const char *bv = (inner[0]=='t')?"true":"false"; int n=(int)strlen(bv); RES_ENSURE(n); memcpy(resolved+rlen,bv,(size_t)n); rlen+=(size_t)n; resolved[rlen]='\0'; folded=1; }
                                    else if (is_str_lit) {
                                        const char *bv;
                                        if (ilen==2 || (ilen==3 && inner[1]=='0') || (ilen==3 && inner[1]=='f') || (ilen==7 && memcmp(inner+1,"false",5)==0)) bv="false"; else bv="true";
                                        int n=(int)strlen(bv); RES_ENSURE(n); memcpy(resolved+rlen,bv,(size_t)n); rlen+=(size_t)n; resolved[rlen]='\0'; folded=1;
                                    }
                                } else if (strcmp(conv_name, "tochar") == 0) {
                                    if (is_str_lit) {
                                        char ch = (ilen>=3)?inner[1]:'\0';
                                        if (ch=='\\' && ilen>=4) { RES_ENSURE(2); resolved[rlen++]=inner[1]; resolved[rlen++]=inner[2]; resolved[rlen]='\0'; }
                                        else { RES_ENSURE(1); resolved[rlen++]=ch; resolved[rlen]='\0'; }
                                        folded=1;
                                    } else if (is_num_lit && !has_dot) {
                                        RES_ENSURE(1); resolved[rlen++] = (char)(unsigned char)atoi(inner); resolved[rlen]='\0'; folded=1;
                                    }
                                }
                                free(inner);
                            }
                        }
                        if (!folded) {
                            int check_cap = 256;
                            char *check = (char*)malloc(check_cap);
                            if (check) { check[0]=0; (void)parse_expression_from_string(vname, table, &check, &check_cap); free(check); }
                            int voff = (int)(vstart - 2 - tok->value);
                            int vtotal = (int)(sp - (vstart - 2) + 2);
                            for (int ci = voff; ci < voff + vtotal; ci++) { RES_ENSURE(1); resolved[rlen++] = tok->value[ci]; }
                        }
                    }
                    }
                }
                sp++; /* point to '}', for-loop will advance past it */
                free(vname);
            } else {
                RES_ENSURE(2); resolved[rlen++] = '{'; resolved[rlen++] = '(';
            }
        } else {
            RES_ENSURE(1); resolved[rlen++] = *sp;
        }
    }
    resolved[rlen] = '\0';
    { free(tok->value); tok->value = ltng_strdup(resolved); }
    free(resolved);
    #undef RES_ENSURE
}

