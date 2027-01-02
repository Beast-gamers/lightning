#include "ltng.h"

static ErrorState *codegen_errors = NULL;
static SymbolTable *codegen_table = NULL;
static CodegenLog *codegen_log = NULL;

/* -------- Phase 4 exception-codegen bookkeeping -------- */
typedef struct {
    char *top_expr;        /* assignment such as _ltng_tf0.prev */
    ASTNode *finally_body;    /* NULL when the try has no finally */
} CgCleanup;

static CgCleanup *g_cleanups = NULL;
static int g_cleanup_count = 0;
static int g_cleanup_cap = 0;
static char **g_exc_save_names = NULL;
static int g_exc_save_count = 0;
static int g_exc_save_cap = 0;
static void _exc_save_push(const char *name){ if(!name) return; if(g_exc_save_count>=g_exc_save_cap){ int nc=g_exc_save_cap?g_exc_save_cap*2:8; char **n=(char**)realloc(g_exc_save_names,nc*sizeof(char*)); if(!n) return; g_exc_save_names=n; g_exc_save_cap=nc; } g_exc_save_names[g_exc_save_count++]=ltng_strdup(name); }
static void _exc_save_pop(void){ if(g_exc_save_count>0){ g_exc_save_count--; free(g_exc_save_names[g_exc_save_count]); g_exc_save_names[g_exc_save_count]=NULL; } }
static void pad(FILE *out, int n);
static void emit_exc_save_free_all(FILE *out, int indent){ for(int i=g_exc_save_count-1;i>=0;i--){ pad(out,indent); fprintf(out, "_ltng_exc_save_rt_pop(&%s); _ltng_exc_saved_free(&%s);\n", g_exc_save_names[i], g_exc_save_names[i]); } }
static int *g_loop_bases = NULL;
static int g_loop_depth = 0;
static int g_loop_cap = 0;

static void ensure_cleanup_cap(void) {
    if (g_cleanup_count < g_cleanup_cap) return;
    int nc = g_cleanup_cap ? g_cleanup_cap * 2 : 64;
    CgCleanup *n = (CgCleanup *)realloc(g_cleanups, nc * sizeof(CgCleanup));
    if (!n) return;
    g_cleanups = n;
    g_cleanup_cap = nc;
}

static void ensure_loop_cap(void) {
    if (g_loop_depth < g_loop_cap) return;
    int nc = g_loop_cap ? g_loop_cap * 2 : 32;
    int *n = (int *)realloc(g_loop_bases, nc * sizeof(int));
    if (!n) return;
    g_loop_bases = n;
    g_loop_cap = nc;
}
static int g_try_uid = 0;
static int g_codegen_in_function = 0;
static ASTNode *g_codegen_current_fn = NULL;
static ASTNode *g_codegen_all_fns = NULL;
static ASTNode *g_codegen_program_fns = NULL;

static void pad(FILE *out, int indent);

typedef struct { ASTNode **items; int count; int cap; } AstPtrList;
static void astptr_push(AstPtrList *l, ASTNode *n){ if(!n) return; for(int i=0;i<l->count;i++) if(l->items[i]==n) return; if(l->count>=l->cap){ int nc=l->cap?l->cap*2:32; ASTNode **nn=(ASTNode**)realloc(l->items,nc*sizeof(ASTNode*)); if(!nn) return; l->items=nn; l->cap=nc; } l->items[l->count++]=n; }
static void collect_const_nodes(ASTNode *n, AstPtrList *out){
    if(!n) return;
    if(n->type == NODE_CONST) astptr_push(out,n);
    collect_const_nodes(n->body,out);
    collect_const_nodes(n->orelse,out);
    collect_const_nodes(n->else_body,out);
    collect_const_nodes(n->cases,out);
    collect_const_nodes(n->params,out);
    collect_const_nodes(n->args,out);
    collect_const_nodes(n->rest_args,out);
    collect_const_nodes(n->index1,out);
    collect_const_nodes(n->index2,out);
    collect_const_nodes(n->index3,out);
    collect_const_nodes(n->next,out);
}
static int const_name_emitted(AstPtrList *l, int upto, const char *name){
    if(!name) return 0;
    for(int i=0;i<upto;i++){ if(l->items[i] && l->items[i]->name && strcmp(l->items[i]->name,name)==0) return 1; }
    return 0;
}

static int _str_contains_name(const char *hay, const char *name) {
    if (!hay || !name || !*name) return 0;
    size_t nlen = strlen(name);
    const char *p = hay;
    while ((p = strstr(p, name)) != NULL) {
        char before = (p == hay) ? 0 : p[-1];
        char after = p[nlen];
        int before_ok = !(isalnum((unsigned char)before) || before == '_');
        int after_ok = !(isalnum((unsigned char)after) || after == '_');
        if (before_ok && after_ok) return 1;
        p++;
    }
    return 0;
}

static int ast_uses_name(ASTNode *n, const char *name) {
    if (!n || !name || !*name) return 0;
    if (_str_contains_name(n->name, name)) return 1;
    if (_str_contains_name(n->value, name)) return 1;
    if (_str_contains_name(n->for_var, name)) return 1;
    if (_str_contains_name(n->for_start, name)) return 1;
    if (_str_contains_name(n->for_end, name)) return 1;
    if (_str_contains_name(n->for_step, name)) return 1;
    if (_str_contains_name(n->array_index, name)) return 1;
    if (_str_contains_name(n->return_obj_base, name)) return 1;
    if (_str_contains_name(n->variadic_name, name)) return 1;
    if (_str_contains_name(n->catch_type, name)) return 1;
    if (n->captures) {
        for (int i = 0; i < n->capture_count; i++) {
            if (_str_contains_name(n->captures[i], name)) return 1;
        }
    }
    if (ast_uses_name(n->body, name)) return 1;
    if (ast_uses_name(n->orelse, name)) return 1;
    if (ast_uses_name(n->else_body, name)) return 1;
    if (ast_uses_name(n->cases, name)) return 1;
    if (ast_uses_name(n->params, name)) return 1;
    if (ast_uses_name(n->args, name)) return 1;
    if (ast_uses_name(n->rest_args, name)) return 1;
    if (ast_uses_name(n->index1, name)) return 1;
    if (ast_uses_name(n->index2, name)) return 1;
    if (ast_uses_name(n->index3, name)) return 1;
    if (ast_uses_name(n->next, name)) return 1;
    return 0;
}

static int top_level_name_used_in_functions(ASTNode *functions, const char *name) {
    for (ASTNode *fn = functions; fn; fn = fn->next) {
        if (ast_uses_name(fn, name)) return 1;
    }
    return 0;
}

static ObjSchema *fn_return_obj_schema(ASTNode *fn) {
    if (!fn || !fn->return_obj_base[0]) return NULL;
    if (fn->return_type != TYPE_OBJECT) return NULL;
    return obj_lookup(fn->return_obj_base);
}

static void emit_obj_return_staging(FILE *out, ASTNode *fn, ASTNode *ret_node, int indent) {
    ObjSchema *sc = fn_return_obj_schema(fn);
    if (!sc || !ret_node) return;
    if (ret_node->var_type != TYPE_OBJECT || !ret_node->value[0]) return;
    /* only for variable/base returns (object value in a named object) */
    if (ret_node->value[0] == '"' || ret_node->value[0] == '(') return;
    char *stage_base = _ltng_cfmt("__ltng_oret_%s", fn->name ? fn->name : "");
    for (int i = 0; i < sc->count; i++) {
        char *src_f = obj_resolve_field_alloc(ret_node->value, sc->fields[i].name);
        char *dst_f = obj_resolve_field_alloc(stage_base, sc->fields[i].name);
        pad(out, indent);
        fprintf(out, "_ltng_ds_set(&%s, %s);\n", dst_f, src_f);
        free(src_f); free(dst_f);
    }
    pad(out, indent);
    fprintf(out, "_ltng_ds_set(&%s, %s);\n", stage_base, ret_node->value);
    free(stage_base);
}

void codegen_set_log(CodegenLog *log) {
    codegen_log = log;
}

ErrorState *codegen_get_errors(void) {
    return codegen_errors;
}

static const char *node_type_name_cg(NodeType t) {
    switch (t) {
        case NODE_WRITE: return "WRITE";
        case NODE_WARN: return "WARN";
        case NODE_READ: return "READ";
        case NODE_UNSET: return "UNSET";
        case NODE_LET: return "LET";
        case NODE_CONST: return "CONST";
        case NODE_SET: return "SET";
        case NODE_IF: return "IF";
        case NODE_ELSE: return "ELSE";
        case NODE_SWITCH: return "SWITCH";
        case NODE_CASE: return "CASE";
        case NODE_BREAK: return "BREAK";
        case NODE_CONTINUE: return "CONTINUE";
        case NODE_WHILE: return "WHILE";
        case NODE_DO_WHILE: return "DO_WHILE";
        case NODE_FOR: return "FOR";
        case NODE_FUNCTION: return "FUNCTION";
        case NODE_RETURN: return "RETURN";
        case NODE_EXIT: return "EXIT";
        case NODE_CALL: return "CALL";
        case NODE_PARAM: return "PARAM";
        case NODE_PROGRAM: return "PROGRAM";
        case NODE_ARRAY_LIT: return "ARRAY_LIT";
        case NODE_ARRAY_ACCESS: return "ARRAY_ACCESS";
        case NODE_ARRAY_PUSH: return "ARRAY_PUSH";
        case NODE_ARRAY_POP: return "ARRAY_POP";
        case NODE_ARRAY_SET: return "ARRAY_SET";
        case NODE_ARRAY_FIELD_SET: return "ARRAY_FIELD_SET";
        case NODE_ARRAY_INSERT: return "ARRAY_INSERT";
        case NODE_ARRAY_REMOVE: return "ARRAY_REMOVE";
        case NODE_ARRAY_COPY: return "ARRAY_COPY";
        case NODE_ARRAY_SLICE: return "ARRAY_SLICE";
        case NODE_ARRAY_SORT: return "ARRAY_SORT";
        case NODE_ARRAY_REVERSE: return "ARRAY_REVERSE";
        case NODE_BLOCK: return "BLOCK";
        case NODE_TRY: return "TRY";
        case NODE_THROW: return "THROW";
        default: return "NODE";
    }
}

static void log_span(FILE *f, const char *src_file, const char *label, int sl,int sc,int el,int ec, const char *c_expr) {
    if (!f) return;
    if (!c_expr || !c_expr[0]) return;
    if (sl > 0) {
        fprintf(f, "  [expr:%s] ltng %s:%d:%d-%d:%d\n", label, src_file ? src_file : "<input>", sl, sc, el, ec);
    } else {
        fprintf(f, "  [expr:%s] ltng-span: unknown\n", label);
    }
    fprintf(f, "    C: %s\n", c_expr);
}

static void log_emitted_node(const char *src_file, ASTNode *node, const char *c_code) {
    if (!codegen_log || !codegen_log->enabled || !codegen_log->file || !node) return;
    fprintf(codegen_log->file, "LTNG %s:%d:%d | %s", src_file ? src_file : "<input>", node->line, node->col, node_type_name_cg(node->type));
    if (node->name && node->name[0]) fprintf(codegen_log->file, " (%s)", node->name);
    fprintf(codegen_log->file, "\n");

    /* expression/codegen-level mappings */
    if (node->type == NODE_IF || node->type == NODE_WHILE || node->type == NODE_DO_WHILE || node->type == NODE_SWITCH) {
        log_span(codegen_log->file, src_file, "condition", node->v_sl,node->v_sc,node->v_el,node->v_ec, node->value);
    } else if (node->type == NODE_SET || node->type == NODE_LET || node->type == NODE_CONST) {
        log_span(codegen_log->file, src_file, "rhs", node->v_sl,node->v_sc,node->v_el,node->v_ec, node->value);
    } else if (node->type == NODE_RETURN || node->type == NODE_EXIT) {
        log_span(codegen_log->file, src_file, "expr", node->v_sl,node->v_sc,node->v_el,node->v_ec, node->value);
    } else if (node->type == NODE_ARRAY_PUSH || node->type == NODE_ARRAY_POP || node->type == NODE_ARRAY_SET ||
               node->type == NODE_ARRAY_INSERT || node->type == NODE_ARRAY_REMOVE || node->type == NODE_ARRAY_COPY ||
               node->type == NODE_ARRAY_SLICE) {
        if (node->value[0]) log_span(codegen_log->file, src_file, "value_or_index", node->v_sl,node->v_sc,node->v_el,node->v_ec, node->value);
        if (node->array_index[0]) log_span(codegen_log->file, src_file, "array_index_or_arg", node->idx_sl,node->idx_sc,node->idx_el,node->idx_ec, node->array_index);
    } else if (node->type == NODE_FOR) {
        log_span(codegen_log->file, src_file, "for_start", node->fs_sl,node->fs_sc,node->fs_el,node->fs_ec, node->for_start);
        log_span(codegen_log->file, src_file, "for_end", node->fe_sl,node->fe_sc,node->fe_el,node->fe_ec, node->for_end);
        if (node->for_step[0]) log_span(codegen_log->file, src_file, "for_step", node->fst_sl,node->fst_sc,node->fst_el,node->fst_ec, node->for_step);
    } else if (node->type == NODE_WRITE) {
        if (node->value[0] || node->is_expr) log_span(codegen_log->file, src_file, "write_value", node->v_sl,node->v_sc,node->v_el,node->v_ec, node->value);
    } else if (node->type == NODE_CASE) {
        if (!node->is_default && node->value[0]) log_span(codegen_log->file, src_file, "case_expr", node->v_sl,node->v_sc,node->v_el,node->v_ec, node->value);
    } else {
        if (node->value[0]) log_span(codegen_log->file, src_file, "value", node->v_sl,node->v_sc,node->v_el,node->v_ec, node->value);
    }

    /* argument-level mappings for calls/writes/other arg-bearing nodes */
    if (node->args) {
        int ai = 0;
        for (ASTNode *a = node->args; a; a = a->next) {
            char *label = _ltng_cfmt("arg[%d]", ai++);
            if(!label) label=(char*)calloc(1,1);
            if (a->value[0] || a->is_expr || a->is_variable) {
                if (a->v_sl > 0) {
                    fprintf(codegen_log->file, "  [expr:%s] ltng %s:%d:%d-%d:%d\n", label, src_file ? src_file : "<input>", a->v_sl,a->v_sc,a->v_el,a->v_ec);
                } else {
                    fprintf(codegen_log->file, "  [expr:%s] ltng-span: unknown\n", label);
                }
                fprintf(codegen_log->file, "    C: %s%s\n", a->value[0]?a->value:"", (a->is_variable && a->value[0])?" (var)":"");
            }
        }
    }

    fprintf(codegen_log->file, "---- C ----\n");
    if (c_code && c_code[0]) {
        fputs(c_code, codegen_log->file);
        if (c_code[strlen(c_code)-1] != '\n') fputc('\n', codegen_log->file);
    }
    fprintf(codegen_log->file, "-----------\n\n");
}

static void pad(FILE *out, int indent) {
    for (int i = 0; i < indent; i++) fputs("    ", out);
}

static void write_c_string(FILE *out, const char *str) {
    for (const char *p = str; *p; p++) {
        if (*p == '\\' && p[1] == '{' && p[2] == '(') {
            fputc('{', out); fputc('(', out);
            p += 2;
            continue;
        }
        switch (*p) {
            case '\\': fputc('\\', out); fputc('\\', out); break;
            case '"': fputc('\\', out); fputc('"', out); break;
            case '\n': fputc('\\', out); fputc('n', out); break;
            case '\t': fputc('\\', out); fputc('t', out); break;
            case '%': fputc('%', out); fputc('%', out); break;
            default: fputc(*p, out); break;
        }
    }
}

/* Emit a C string literal body without doubling percent signs (used for
   constants that are never interpreted as printf format strings). */
static void write_c_string_raw(FILE *out, const char *str) {
    for (const char *p = str; *p; p++) {
        switch (*p) {
            case '\\': fputs("\\\\", out); break;
            case '"': fputs("\\\"", out); break;
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            case '\t': fputs("\\t", out); break;
            default: fputc(*p, out); break;
        }
    }
}

static const char *bool_to_str(const char *val) {
    if (strcmp(val, "true") == 0 || strcmp(val, "t") == 0) return "true";
    return "false";
}

static const char *default_for(VarType t) {
    switch (t) {
        case TYPE_INT: return "0";
        case TYPE_FLOAT: return "0";
        case TYPE_NUM: return "0";
        case TYPE_STRING: return "";
        case TYPE_CHAR: return "";
        case TYPE_BOOL: return "false";
        case TYPE_OBJECT: return "";
        case TYPE_NULL: return "";
        case TYPE_VOID: return "";
        case TYPE_ARRAY: return "";
    }
    return "";
}

static int is_simple_var_or_keyword(const char *name, SymbolTable *table) {
    if (strcmp(name, "true") == 0 || strcmp(name, "t") == 0 ||
        strcmp(name, "false") == 0 || strcmp(name, "f") == 0) return 1;
    if (strcmp(name, "int") == 0 || strcmp(name, "string") == 0 ||
        strcmp(name, "bool") == 0 || strcmp(name, "obj") == 0 ||
        strcmp(name, "typeof") == 0 ||
        strcmp(name, "let") == 0 || strcmp(name, "const") == 0 ||
        strcmp(name, "set") == 0 || strcmp(name, "write") == 0 ||
        strcmp(name, "read") == 0) return 1;
    char *mvname = mangle_name_alloc(name);
    int _has = symbol_table_has(table, mvname);
    free(mvname);
    if (_has) return 1;
    return 0;
}

static const char *ltng_interp_end(const char *p) {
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

static void codegen_assign_interpolated(FILE *out, const char *varname, const char *str, int indent) {
    pad(out, indent);
    fprintf(out, "_ltng_ds_setfmt(&%s, \"", varname);
    int arg_count = 0;
    const char *p;
    for (p = str; *p; ) {
        if (*p == '<') {
            p++;
            while (*p && *p != '>') {
                char *tmp_s = (char*)malloc(2); if(tmp_s){tmp_s[0]=*p; tmp_s[1]=0; write_c_string(out, tmp_s); free(tmp_s);}
                p++;
            }
            if (*p == '>') p++;
        } else if (*p == '\\' && p[1] == '{' && p[2] == '(') {
            write_c_string(out, "{(");
            p += 3;
        } else if (*p == '{' && p[1] == '(') {
            p += 2;
            const char *start = p;
            const char *end = ltng_interp_end(p);
            if (end) {
                p = end;
                int len = (int)(p - start);
                char *vname = (char*)malloc((size_t)len + 1);
                if (!vname) { p++; continue; }
                memcpy(vname, start, (size_t)len);
                vname[len] = '\0';
                if (is_simple_var_or_keyword(vname, codegen_table)) {
                    fprintf(out, "%%s");
                } else {
                    int expr_out_sz = 256;
                    char *expr_out = (char*)malloc(expr_out_sz);
                    if (!expr_out) expr_out_sz = 0;
                    if (expr_out) expr_out[0] = 0;
                    VarType etype = expr_out ? parse_expression_from_string(vname, codegen_table, &expr_out, &expr_out_sz) : TYPE_INT;
                    if ((etype == TYPE_FLOAT || etype == TYPE_NUM)) {
                        fprintf(out, "%%g");
                    } else if (etype == TYPE_STRING || etype == TYPE_CHAR || etype == TYPE_OBJECT) {
                        fprintf(out, "%%s");
                    } else if (etype == TYPE_BOOL) {
                        fprintf(out, "%%s");
                    } else {
                        fprintf(out, "%%lld");
                    }
                    free(expr_out);
                }
                free(vname);
                arg_count++;
                p += 2;
            } else {
                write_c_string(out, "{(");
            }
        } else if (*p == '%') {
            fprintf(out, "%%%%");
            p++;
        } else {
            char *tmp_s = (char*)malloc(2);
            if(tmp_s){ tmp_s[0]=*p; tmp_s[1]=0; write_c_string(out, tmp_s); free(tmp_s); }
            p++;
        }
    }
    fprintf(out, "\"");
    if (arg_count > 0) {
        for (p = str; *p; ) {
            if (*p == '<') {
                p++;
                while (*p && *p != '>') p++;
                if (*p == '>') p++;
            } else if (*p == '\\' && p[1] == '{' && p[2] == '(') {
            write_c_string(out, "{(");
            p += 3;
        } else if (*p == '{' && p[1] == '(') {
                p += 2;
                const char *start = p;
                const char *end = ltng_interp_end(p);
                if (end) {
                    p = end;
                    int len = (int)(p - start);
                    char *vname = (char*)malloc((size_t)len + 1);
                    if (!vname) { p++; continue; }
                    memcpy(vname, start, (size_t)len);
                    vname[len] = '\0';
                    if (strcmp(vname, "true") == 0 || strcmp(vname, "t") == 0) {
                        fprintf(out, ", \"true\"");
                    } else if (strcmp(vname, "false") == 0 || strcmp(vname, "f") == 0) {
                        fprintf(out, ", \"false\"");
                    } else if (is_simple_var_or_keyword(vname, codegen_table)) {
                        char *mvname = mangle_name_alloc(vname);
                        if (symbol_table_has(codegen_table, mvname)) {
                            fprintf(out, ", %s", mvname);
                        } else {
                            fprintf(out, ", \"%s\"", vname);
                        }
                        free(mvname);
                    } else {
                        int expr_out_sz = 256;
                        char *expr_out = (char*)malloc(expr_out_sz);
                        if (!expr_out) expr_out_sz = 0;
                        if (expr_out) expr_out[0] = 0;
                        VarType etype = expr_out ? parse_expression_from_string(vname, codegen_table, &expr_out, &expr_out_sz) : TYPE_INT;
                        if ((etype == TYPE_FLOAT || etype == TYPE_NUM)) {
                            fprintf(out, ", (double)(%s)", expr_out);
                        } else if (etype == TYPE_STRING || etype == TYPE_CHAR || etype == TYPE_OBJECT) {
                            fprintf(out, ", %s", expr_out);
                        } else if (etype == TYPE_BOOL) {
                            fprintf(out, ", ((%s)?\"true\":\"false\")", expr_out);
                        } else {
                            fprintf(out, ", (long long)(%s)", expr_out);
                        }
                        free(expr_out);
                    }
                    free(vname);
                    arg_count++;
                    p += 2;
                }
            } else {
                p++;
            }
        }
    }
    fprintf(out, ");\n");
}

static void codegen_write_interpolated(FILE *out, const char *str, int indent, int no_nl) {
    (void)no_nl;
    pad(out, indent);
    fprintf(out, "printf(\"");
    int arg_count = 0;
    const char *p;
    for (p = str; *p; ) {
        if (*p == '<') {
            p++;
            while (*p && *p != '>') {
                char *tmp_s = (char*)malloc(2); if(tmp_s){tmp_s[0]=*p; tmp_s[1]=0; write_c_string(out, tmp_s); free(tmp_s);}
                p++;
            }
            if (*p == '>') p++;
        } else if (*p == '\\' && p[1] == '{' && p[2] == '(') {
            write_c_string(out, "{(");
            p += 3;
        } else if (*p == '{' && p[1] == '(') {
            p += 2;
            const char *start = p;
            const char *end = ltng_interp_end(p);
            if (end) {
                p = end;
                int len = (int)(p - start);
                char *vname = (char*)malloc((size_t)len + 1);
                if (!vname) { p++; continue; }
                memcpy(vname, start, (size_t)len);
                vname[len] = '\0';
                if (is_simple_var_or_keyword(vname, codegen_table)) {
                    fprintf(out, "%%s");
                } else {
                    int expr_out_sz = 256;
                    char *expr_out = (char*)malloc(expr_out_sz);
                    if (!expr_out) expr_out_sz = 0;
                    if (expr_out) expr_out[0] = 0;
                    VarType etype = expr_out ? parse_expression_from_string(vname, codegen_table, &expr_out, &expr_out_sz) : TYPE_INT;
                    if ((etype == TYPE_FLOAT || etype == TYPE_NUM)) {
                        fprintf(out, "%%g");
                    } else if (etype == TYPE_STRING || etype == TYPE_CHAR || etype == TYPE_OBJECT) {
                        fprintf(out, "%%s");
                    } else if (etype == TYPE_BOOL) {
                        fprintf(out, "%%s");
                    } else {
                        fprintf(out, "%%lld");
                    }
                    free(expr_out);
                }
                free(vname);
                arg_count++;
                p += 2;
            } else {
                write_c_string(out, "{(");
            }
        } else if (*p == '%') {
            fprintf(out, "%%%%");
            p++;
        } else {
            char *tmp_s = (char*)malloc(2);
            if(tmp_s){ tmp_s[0]=*p; tmp_s[1]=0; write_c_string(out, tmp_s); free(tmp_s); }
            p++;
        }
    }
    fprintf(out, "\\n\"");
    if (arg_count > 0) {
        for (p = str; *p; ) {
            if (*p == '<') {
                p++;
                while (*p && *p != '>') p++;
                if (*p == '>') p++;
            } else if (*p == '\\' && p[1] == '{' && p[2] == '(') {
            write_c_string(out, "{(");
            p += 3;
        } else if (*p == '{' && p[1] == '(') {
                p += 2;
                const char *start = p;
                const char *end = ltng_interp_end(p);
                if (end) {
                    p = end;
                    int len = (int)(p - start);
                    char *vname = (char*)malloc((size_t)len + 1);
                    if (!vname) { p++; continue; }
                    memcpy(vname, start, (size_t)len);
                    vname[len] = '\0';
                    if (strcmp(vname, "true") == 0 || strcmp(vname, "t") == 0) {
                        fprintf(out, ", \"true\"");
                    } else if (strcmp(vname, "false") == 0 || strcmp(vname, "f") == 0) {
                        fprintf(out, ", \"false\"");
                    } else if (is_simple_var_or_keyword(vname, codegen_table)) {
                        char *mvname = mangle_name_alloc(vname);
                        if (symbol_table_has(codegen_table, mvname)) {
                            fprintf(out, ", %s", mvname);
                        } else {
                            fprintf(out, ", \"%s\"", vname);
                        }
                        free(mvname);
                    } else {
                        int expr_out_sz = 256;
                        char *expr_out = (char*)malloc(expr_out_sz);
                        if (!expr_out) expr_out_sz = 0;
                        if (expr_out) expr_out[0] = 0;
                        VarType etype = expr_out ? parse_expression_from_string(vname, codegen_table, &expr_out, &expr_out_sz) : TYPE_INT;
                        if ((etype == TYPE_FLOAT || etype == TYPE_NUM)) {
                            fprintf(out, ", (double)(%s)", expr_out);
                        } else if (etype == TYPE_STRING || etype == TYPE_CHAR || etype == TYPE_OBJECT) {
                            fprintf(out, ", %s", expr_out);
                        } else if (etype == TYPE_BOOL) {
                            fprintf(out, ", ((%s)?\"true\":\"false\")", expr_out);
                        } else {
                            fprintf(out, ", (long long)(%s)", expr_out);
                        }
                        free(expr_out);
                    }
                    free(vname);
                    arg_count++;
                    p += 2;
                }
            } else {
                p++;
            }
        }
    }
    fprintf(out, ");\n");
}

static int has_interpolation(const char *str) {
    for (const char *p = str; *p; p++) {
        if (*p == '\\' && p[1] == '{' && p[2] == '(') { p += 2; continue; }
        if (*p == '{' && p[1] == '(') return 1;
    }
    return 0;
}

static int is_var_captured_by_nested(ASTNode *fn, ASTNode *all_fns, const char *var_cname) {
    if (!fn || !all_fns || !var_cname || !var_cname[0]) return 0;
    char *prefix = _ltng_cfmt("%s__", fn->name ? fn->name : "");
    size_t plen = strlen(prefix ? prefix : "");
    for (ASTNode *nf = all_fns; nf; nf = nf->next) {
        if (!prefix || strncmp(nf->name, prefix, plen) != 0) continue;
        for (int i = 0; i < nf->capture_count; i++) {
            if (strcmp(nf->captures[i], var_cname) == 0) { free(prefix); return 1; }
        }
    }
    free(prefix);
    return 0;
}


static int cg_find_top_binop(const char *expr, char op, int *out_pos) {
    int depth = 0, in_str = 0, in_chr = 0, esc = 0;
    int last = -1;
    for (int i = 0; expr[i]; i++) {
        char c = expr[i];
        if (in_str) { if (esc) esc = 0; else if (c == '\\') esc = 1; else if (c == '"') in_str = 0; continue; }
        if (in_chr) { if (esc) esc = 0; else if (c == '\\') esc = 1; else if (c == '\'') in_chr = 0; continue; }
        if (c == '"') { in_str = 1; continue; }
        if (c == '\'') { in_chr = 1; continue; }
        if (c == '(' || c == '[' || c == '{') { depth++; continue; }
        if (c == ')' || c == ']' || c == '}') { if (depth > 0) depth--; continue; }
        if (depth == 0 && c == op) {
            last = i;
        }
    }
    if (last >= 0) { *out_pos = last; return 1; }
    return 0;
}

/* Rewrite / and % into safe runtime helpers. Mode: 0=int, 1=float, 2=generic (uses double-safe div, int-safe mod via fmod when needed? prefer int mod only if clearly int).
   For broad coverage we apply a conservative best-effort transform on top-level binary ops within each scanned segment. */
static int cg_expr_has_divmod(const char *expr) {
    int depth = 0, in_str = 0, in_chr = 0, esc = 0;
    for (int i = 0; expr[i]; i++) {
        char c = expr[i];
        if (in_str) { if (esc) esc = 0; else if (c == '\\') esc = 1; else if (c == '"') in_str = 0; continue; }
        if (in_chr) { if (esc) esc = 0; else if (c == '\\') esc = 1; else if (c == '\'') in_chr = 0; continue; }
        if (c == '"') { in_str = 1; continue; }
        if (c == '\'') { in_chr = 1; continue; }
        if (c == '(' || c == '[' || c == '{') { depth++; continue; }
        if (c == ')' || c == ']' || c == '}') { if (depth > 0) depth--; continue; }
        if ((c == '/' || c == '%') && depth == 0) return 1;
    }
    return 0;
}

static int cg_rewrite_divmod(char *out, size_t outsz, const char *expr, int is_float, int line, int col) {
    if (!expr || !expr[0]) return 0;
    if (!strchr(expr, '/') && !strchr(expr, '%')) return 0;

    size_t expr_len = strlen(expr);
    char *tmp = (char*)malloc(expr_len + 1);
    if (!tmp) return 0;
    memcpy(tmp, expr, expr_len + 1);

    /* trim */
    char *t = tmp; while (*t==' '||*t=='\t'||*t=='\n'||*t=='\r') t++;
    size_t L = strlen(t); while (L>0 && (t[L-1]==' '||t[L-1]=='\t'||t[L-1]=='\n'||t[L-1]=='\r')) { t[--L]=0; }

    /* Unwrap one layer of outer parens that wrap the whole expression (repeat a few times) */
    for (int pass = 0; pass < 4; pass++) {
        L = strlen(t);
        if (L>=2 && t[0]=='(' && t[L-1]==')') {
            int d=0,in_s=0,in_c=0,esc=0,ok=1;
            for (size_t i=0;i<L;i++){ char c=t[i];
                if(in_s){ if(esc)esc=0; else if(c=='\\')esc=1; else if(c=='"')in_s=0; continue; }
                if(in_c){ if(esc)esc=0; else if(c=='\\')esc=1; else if(c=='\'')in_c=0; continue; }
                if(c=='"'){in_s=1;continue;} if(c=='\''){in_c=1;continue;}
                if(c=='(')d++; else if(c==')'){d--; if(d==0 && i+1<L){ok=0;break;}}
            }
            if(ok && d==0){ t[L-1]=0; t++; while(*t==' '||*t=='\t') t++; continue; }
        }
        break;
    }

    /* Only rewrite if there's a div/mod at top level in this (possibly unwrapped) expr. */
    if (!cg_expr_has_divmod(t)) { free(tmp); return 0; }

    int pdiv=-1, pmod=-1;
    cg_find_top_binop(t, '/', &pdiv);
    cg_find_top_binop(t, '%', &pmod);
    int pos = -1; char op = 0;
    if (pmod > pdiv) { pos = pmod; op = '%'; } else if (pdiv >= 0) { pos = pdiv; op = '/'; }
    if (pos < 0) { free(tmp); return 0; }

    size_t tl = strlen(t);

    /* Find RHS operand boundary: stop at top-level operator with precedence <= * / % */
    int rhs_end = (int)tl;
    {
        int d=0, in_s=0, in_c=0, esc2=0;
        for (int i = pos + 1; t[i]; i++) {
            char c = t[i];
            if (in_s) { if (esc2) esc2=0; else if (c=='\\') esc2=1; else if (c=='"') in_s=0; continue; }
            if (in_c) { if (esc2) esc2=0; else if (c=='\\') esc2=1; else if (c=='\'') in_c=0; continue; }
            if (c=='"') { in_s=1; continue; }
            if (c=='\'') { in_c=1; continue; }
            if (c=='('||c=='['||c=='{') { d++; continue; }
            if (c==')'||c==']'||c=='}') { if (d>0) d--; continue; }
            if (d != 0) continue;
            /* at top level: stop at operators with precedence <= * / % */
            if (c=='+' || c=='-') {
                /* skip unary +/- */
                int k=i-1; while (k>pos && (t[k]==' '||t[k]=='\t')) k--;
                char prev = (k>pos) ? t[k] : 0;
                int unary = (!prev || prev=='('||prev=='['||prev==','||prev=='='||prev=='?'||prev==':'||
                             prev=='!'||prev=='<'||prev=='>'||prev=='&'||prev=='|'||prev=='^'||prev=='%'||
                             prev=='+'||prev=='-'||prev=='*'||prev=='/');
                if (!unary) { rhs_end = i; break; }
            } else if (c=='*' || c=='/' || c=='%') { rhs_end = i; break; }
            else if (c=='=' || c=='!' || c=='<' || c=='>' || c=='&' || c=='|' || c=='^' || c=='?' || c==':') { rhs_end = i; break; }
            else if (c==',') { rhs_end = i; break; }
        }
    }

    char *lhs_raw = (char*)malloc((size_t)pos + 1);
    char *rhs_raw = (char*)malloc((size_t)(rhs_end - pos - 1) + 1);
    char *rhs_tail = (char*)malloc(tl - (size_t)rhs_end + 1);
    if(!lhs_raw||!rhs_raw||!rhs_tail){ free(lhs_raw); free(rhs_raw); free(rhs_tail); free(tmp); return 0; }
    memcpy(lhs_raw, t, (size_t)pos); lhs_raw[pos]=0;
    memcpy(rhs_raw, t+pos+1, (size_t)(rhs_end-pos-1)); rhs_raw[rhs_end-pos-1]=0;
    memcpy(rhs_tail, t+rhs_end, tl-(size_t)rhs_end); rhs_tail[tl-rhs_end]=0;

    /* trim lhs/rhs */
    char *a=lhs_raw; while(*a==' '||*a=='\t') a++; size_t la=strlen(a); while(la>0&&(a[la-1]==' '||a[la-1]=='\t')) a[--la]=0;
    char *b=rhs_raw; while(*b==' '||*b=='\t') b++; size_t lb=strlen(b); while(lb>0&&(b[lb-1]==' '||b[lb-1]=='\t')) b[--lb]=0;
    if (!*a || !*b) { free(lhs_raw); free(rhs_raw); free(rhs_tail); free(tmp); return 0; }

    /* Recursively rewrite lhs to protect inner left-associative ops (e.g. a/b/c). */
    size_t lhs_cap = outsz > 0 ? outsz : (strlen(a) + 64);
    char *lhs_rw = (char*)malloc(lhs_cap);
    if(!lhs_rw){ free(lhs_raw); free(rhs_raw); free(rhs_tail); free(tmp); return 0; }
    int lhs_changed = cg_rewrite_divmod(lhs_rw, lhs_cap, a, is_float, line, col);
    const char *lhs_final = lhs_changed ? lhs_rw : a;

    {
        const char *_fmt = is_float ? (op=='/'?"_LTNG_DIV_D(%s,%s,%d,%d)":"_LTNG_FMOD_D(%s,%s,%d,%d)")
                                     : (op=='/'?"_LTNG_DIV_LL(%s,%s,%d,%d)":"_LTNG_MOD_LL(%s,%s,%d,%d)");
        int _n = snprintf(NULL,0,_fmt, lhs_final,b,line,col);
        size_t tail_len = strlen(rhs_tail);
        if (_n < 0 || (size_t)_n + tail_len >= outsz) { free(lhs_rw); free(lhs_raw); free(rhs_raw); free(rhs_tail); free(tmp); return 0; }
        snprintf(out,outsz,_fmt, lhs_final,b,line,col);
        strcat(out, rhs_tail);
    }
    int _tail_has = cg_expr_has_divmod(rhs_tail);
    free(lhs_rw); free(lhs_raw); free(rhs_raw); free(rhs_tail); free(tmp);
    if (_tail_has) {
        char *_again = (char*)malloc(outsz);
        if (_again) {
            if (cg_rewrite_divmod(_again, outsz, out, is_float, line, col)) {
                snprintf(out, outsz, "%s", _again);
            }
            free(_again);
        }
    }
    return 1;
}

/* Try float-mode rewrite first (safer for mixed/unknown numeric exprs in conditions/returns), then int-mode. */
static int __attribute__((unused)) cg_rewrite_divmod_auto(char *out, size_t outsz, const char *expr, int prefer_float, int line, int col) {
    if (!expr || !cg_expr_has_divmod(expr)) return 0;
    if (prefer_float) return cg_rewrite_divmod(out, outsz, expr, 1, line, col);
    /* heuristic: if expr contains atof or '.' outside strings, treat as float */
    int in_s=0,in_c=0,esc=0,has_dot=0;
    for (const char *p=expr; *p; p++) {
        char c=*p;
        if(in_s){ if(esc)esc=0; else if(c=='\\')esc=1; else if(c=='"')in_s=0; continue; }
        if(in_c){ if(esc)esc=0; else if(c=='\\')esc=1; else if(c=='\'')in_c=0; continue; }
        if(c=='"'){in_s=1;continue;} if(c=='\''){in_c=1;continue;}
        if(c=='.') has_dot=1;
    }
    if (has_dot || strstr(expr, "atof(") || strstr(expr, "(double)")) return cg_rewrite_divmod(out, outsz, expr, 1, line, col);
    return cg_rewrite_divmod(out, outsz, expr, 0, line, col);
}

static char **g_obj_fields_declared = NULL;
static int g_obj_fields_declared_count = 0;
static int g_obj_fields_declared_cap = 0;
static int obj_fields_were_declared(const char *name) {
    if (!name) return 0;
    for (int i = 0; i < g_obj_fields_declared_count; i++) if (strcmp(g_obj_fields_declared[i], name) == 0) return 1;
    return 0;
}
static void mark_obj_fields_declared(const char *name) {
    if (!name || obj_fields_were_declared(name)) return;
    if (g_obj_fields_declared_count >= g_obj_fields_declared_cap) {
        int nc = g_obj_fields_declared_cap ? g_obj_fields_declared_cap * 2 : 64;
        char **nn = (char**)realloc(g_obj_fields_declared, nc * sizeof(char*));
        if (!nn) return;
        g_obj_fields_declared = nn; g_obj_fields_declared_cap = nc;
    }
    g_obj_fields_declared[g_obj_fields_declared_count++] = ltng_strdup(name);
}


static void cg_emit_static_obj_field_decls(FILE *out, const char *obj_name, ObjSchema *sc) {
    if (!sc) return;
    for (int fi = 0; fi < sc->count; fi++) {
        char *fv = obj_resolve_field_alloc(obj_name, sc->fields[fi].name);
        fprintf(out, "static char *%s = NULL;\n", fv);
        if (sc->fields[fi].type == TYPE_OBJECT) {
            ObjSchema *sub = obj_lookup(fv);
            if (sub) cg_emit_static_obj_field_decls(out, fv, sub);
        }
        free(fv);
    }
}

static void cg_emit_preamble_obj_fields(FILE *out, const char *obj_name, ObjSchema *sc, int is_global_promoted) {
    if (!sc) return;
    for (int fi = 0; fi < sc->count; fi++) {
        char *fv = obj_resolve_field_alloc(obj_name, sc->fields[fi].name);
        if (is_global_promoted) fprintf(out, "    %s = _ltng_ds_new(\"", fv);
        else fprintf(out, "    char *%s = _ltng_ds_new(\"", fv);
        if (sc->fields[fi].type == TYPE_OBJECT) {
            fprintf(out, "object");
        } else {
            const char *_v = sc->fields[fi].value ? sc->fields[fi].value : "";
            write_c_string(out, _v);
        }
        fprintf(out, "\");\n");
        fprintf(out, "    _ltng_locals_track_slot(&%s);\n", fv);
        if (sc->fields[fi].type == TYPE_OBJECT) {
            ObjSchema *_sub = obj_lookup(fv);
            if (_sub) cg_emit_preamble_obj_fields(out, fv, _sub, is_global_promoted);
        }
        free(fv);
    }
}

static void cg_emit_object_fields(FILE *out, const char *obj_name, ObjSchema *sc, int indent, int need_field_decl) {
    if (!sc) return;
    for (int i = 0; i < sc->count; i++) {
        char *fv = obj_resolve_field_alloc(obj_name, sc->fields[i].name);
        if (need_field_decl) {
            pad(out, indent);
            fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", fv);
            pad(out, indent);
            fprintf(out, "_ltng_locals_track_slot(&%s);\n", fv);
        }
        if (sc->fields[i].type == TYPE_ARRAY) {
            int _slots = sc->fields[i].array_elem_count; if(_slots<1)_slots=1;
            pad(out, indent);
            fprintf(out, "{ int __fl=0,__fc=0; LtngValue *__fd=_ltng_arr_new(%d); ", _slots);
            const char *av = sc->fields[i].value ? sc->fields[i].value : "";
            int _ec = 0;
            while (*av && _ec < sc->fields[i].array_elem_count) {
                if (*av=='|') av++;
                const char *ae = av; while(*ae && !(*ae == '|' && *(ae+1) != '|')) { if (*ae=='|' && *(ae+1)=='|') { ae+=2; continue; } ae++; }
                int alen = (int)(ae-av);
                if (alen > 1 && (unsigned char)av[0] == 0x01) {
                    if (alen > 3 && av[1] == '(' && av[2] == '{') {
                        fprintf(out, "_ltng_arr_push(&__fd,&__fl,&__fc,");
                        fwrite(av+1, 1, (size_t)alen-1, out);
                        fprintf(out, "); ");
                    } else {
                    char *_ename = (char*)malloc((size_t)alen);
                    if (_ename) {
                        memcpy(_ename, av+1, (size_t)alen-1);
                        _ename[alen-1] = 0;
                        ObjSchema *_eosc = obj_lookup(_ename);
                        if (_eosc) {
                            fprintf(out, "{ _ltng_objh *__oh = _ltng_objh_new(%d); ", _eosc->count);
                            for (int _oi = 0; _oi < _eosc->count; _oi++) {
                                char *_fv2 = obj_resolve_field_alloc(_ename, _eosc->fields[_oi].name);
                                fprintf(out, "_ltng_objh_set(__oh, \"%s\", %s ? %s : \"\"); ", _eosc->fields[_oi].name, _fv2, _fv2);
                                free(_fv2);
                            }
                            fprintf(out, "char *__apv = _ltng_objh_box(__oh); _ltng_arr_push(&__fd,&__fl,&__fc,__apv); } ");
                        } else {
                            fprintf(out, "_ltng_arr_push(&__fd,&__fl,&__fc,\"");
                            for(int k=0;k<alen;k++){ if(av[k]=='"'||av[k]=='\\') fputc('\\',out); fputc(av[k],out); }
                            fprintf(out, "\"); ");
                        }
                        free(_ename);
                    }
                    }
                } else {
                    fprintf(out, "_ltng_arr_push(&__fd,&__fl,&__fc,\"");
                    for(int k=0;k<alen;k++){ if(av[k]=='"'||av[k]=='\\') fputc('\\',out); fputc(av[k],out); }
                    fprintf(out, "\"); ");
                }
                av = ae; _ec++;
            }
            fprintf(out, "char *__ah=_ltng_ah_pack(__fd,__fl,__fc); _ltng_ds_set(&%s, __ah); _ltng_arr_free(__fd,__fl); }\n", fv);
        } else if (sc->fields[i].type == TYPE_OBJECT) {
            pad(out, indent);
            fprintf(out, "_ltng_ds_set(&%s, \"object\");\n", fv);
            ObjSchema *_sub = obj_lookup(fv);
            if (_sub) cg_emit_object_fields(out, fv, _sub, indent, need_field_decl);
        } else {
            const char *_fv = sc->fields[i].value ? sc->fields[i].value : "";
            if ((unsigned char)_fv[0] == 0x01 && _fv[1] == '(' && _fv[2] == '{' && strchr(_fv + 1, '\x01') == NULL) {
                pad(out, indent);
                fprintf(out, "_ltng_ds_set(&%s, %s);\n", fv, _fv + 1);
            } else {
                pad(out, indent);
                fprintf(out, "_ltng_ds_set(&%s, \"", fv);
                { const char *v=_fv; for(;*v;v++){ if(*v=='\\'||*v=='"') fputc('\\',out); if(*v=='\n'){fputs("\\n",out);} else if(*v=='\t'){fputs("\\t",out);} else fputc(*v,out);} }
                fprintf(out, "\");\n");
            }
        }
        free(fv);
    }
}

static void codegen_assign(FILE *out, ASTNode *node, int indent) {
    int declare_here = 1;
    if (codegen_table && symbol_table_has_local(codegen_table, node->name)) {
        /* Global-scope variables are pre-declared in main preamble */
        declare_here = 0;
    }
    if (node->type == NODE_CONST) {
        /* Flat-scope const: always uses file-scope global storage. */
        declare_here = 0;
    }
        if (node->var_type == TYPE_OBJECT) {
        if (declare_here) {
            pad(out, indent);
            fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", node->name);
            if (declare_here) {
                pad(out, indent);
                fprintf(out, "_ltng_locals_track_slot(&%s);\n", node->name);
            }
        }
        ObjSchema *sc = obj_lookup(node->name);
        if (sc) {
            int need_field_decl = !obj_fields_were_declared(node->name);
            pad(out, indent);
            fprintf(out, "_ltng_ds_set(&%s, \"", node->name);
            { const char *v=sc->default_val; for(;*v;v++){ if(*v=='\\'||*v=='"') fputc('\\',out); if(*v=='\n'){fputs("\\n",out);} else if(*v=='\t'){fputs("\\t",out);} else fputc(*v,out);} }
            fprintf(out, "\");\n");
            cg_emit_object_fields(out, node->name, sc, indent, need_field_decl && declare_here);
            if (need_field_decl) mark_obj_fields_declared(node->name);
        } else {
            pad(out, indent);
            fprintf(out, "_ltng_ds_set(&%s, \"\");\n", node->name);
        }
        if (node->is_expr && node->value[0]) {
            pad(out, indent);
            fprintf(out, "_ltng_ds_set(&%s, %s);\n", node->name, node->value);
        }
        return;
    }
    if (node->var_type == TYPE_ARRAY) {
        char *ahv = _ltng_cfmt("%s__ah", node->name ? node->name : "");
        /* Array from expression returning an _ltng_ah handle (e.g. function call or alias). */
        if (node->is_expr && node->array_elem_count == 0) {
            pad(out, indent);
            if (node->type == NODE_CONST || (!g_codegen_in_function && declare_here == 0 && node->type == NODE_LET && top_level_name_used_in_functions(g_codegen_program_fns, node->name))) {
                fprintf(out, "%s = _ltng_ah_unbox(%s);\n", ahv, node->value);
            } else {
                fprintf(out, "_ltng_ah *%s = _ltng_ah_unbox(%s);\n", ahv, node->value);
            }
            pad(out, indent);
            fprintf(out, "if (!%s) %s = _ltng_ah_new_copy(NULL,0,0);\n", ahv, ahv);
            pad(out, indent);
            if (node->type == NODE_CONST) fprintf(out, "_ltng_at_track_pin(&%s);\n", ahv);
            else fprintf(out, "_ltng_at_track(&%s);\n", ahv);
            free(ahv);
            return;
        }
        /* Fresh array: create ah and push literal elements. */
        int slots = node->array_elem_count;
        if (node->array_dim_count >= 1 && node->array_dims != NULL) {
            int product = 1;
            for (int d = 0; d < node->array_dim_count; d++) {
                if (node->array_dims[d] <= 0) { product = 0; break; }
                product *= node->array_dims[d];
            }
            if (product > slots) slots = product;
        }
        if (slots < 1) slots = 1;
        pad(out, indent);
        if (node->type == NODE_CONST || (!g_codegen_in_function && declare_here == 0 && node->type == NODE_LET && top_level_name_used_in_functions(g_codegen_program_fns, node->name))) {
            fprintf(out, "%s = _ltng_ah_new(%d);\n", ahv, slots);
        } else {
            fprintf(out, "_ltng_ah *%s = _ltng_ah_new(%d);\n", ahv, slots);
        }
        pad(out, indent);
        if (node->type == NODE_CONST) fprintf(out, "_ltng_at_track_pin(&%s);\n", ahv);
        else fprintf(out, "_ltng_at_track(&%s);\n", ahv);
        {
            char *arrname = _ltng_cfmt("%s->d", ahv);
            const char *val = node->value;
            int elem_idx = 0;
            while (*val && elem_idx < node->array_elem_count) {
                if (*val == '|') val++;
                const char *end = val;
                while (*end && !(*end == '|' && *(end+1) != '|')) { if (*end == '|' && *(end+1) == '|') { end += 2; continue; } end++; }
                int vlen = (int)(end - val);
                pad(out, indent);
                if (vlen > 0 && val[0] == '\x01') {
                    {
                        int _enl = vlen - 1; if (_enl < 0) _enl = 0;
                        char *_en = (char *)malloc((size_t)_enl + 1);
                        if (_en) {
                            memcpy(_en, val + 1, _enl); _en[_enl] = 0;
                            ObjSchema *_eosc = obj_lookup(_en);
                            if (_eosc) {
                                fprintf(out, "{ _ltng_objh *__oh = _ltng_objh_new(%d); ", _eosc->count);
                                for (int _oi = 0; _oi < _eosc->count; _oi++) {
                                    char *_fv = obj_resolve_field_alloc(_en, _eosc->fields[_oi].name);
                                    fprintf(out, "_ltng_objh_set(__oh, \"%s\", %s ? %s : \"\"); ", _eosc->fields[_oi].name, _fv, _fv);
                                    free(_fv);
                                }
                                fprintf(out, "char *__apv = _ltng_objh_box(__oh); _ltng_arr_push(&%s, &%s->len, &%s->cap, __apv); }\n",
                                    arrname, ahv, ahv);
                            } else {
                                fprintf(out, "_ltng_arr_push(&%s, &%s->len, &%s->cap, %.*s);\n",
                                    arrname, ahv, ahv, vlen - 1, val + 1);
                            }
                            free(_en);
                        }
                    }
                } else {
                    fprintf(out, "_ltng_arr_push(&%s, &%s->len, &%s->cap, \"",
                        arrname, ahv, ahv);
                    for (int i = 0; i < vlen; i++) {
                        if (val[i] == '"' || val[i] == '\\') fputc('\\', out);
                        fputc(val[i], out);
                    }
                    fprintf(out, "\");\n");
                }
                val = end;
                elem_idx++;
            }
            free(arrname);
        }
        free(ahv);
        return;
    }
    int _is_captured = (g_codegen_current_fn && g_codegen_all_fns &&
                        is_var_captured_by_nested(g_codegen_current_fn, g_codegen_all_fns, node->name));
    if (node->is_expr) {
        int _decl_vv = 0;
        if (declare_here) {
            pad(out, indent);
            if (_is_captured) fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", node->name);
            else fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", node->name);
            pad(out, indent);
            fprintf(out, "_ltng_locals_track_slot(&%s);\n", node->name);
            if ((node->var_type == TYPE_NULL || node->var_type == TYPE_NUM) && g_codegen_in_function) {
                pad(out, indent);
                fprintf(out, "LtngValue _ltng_vv_%s = _ltng_v_null();\n", node->name);
                _decl_vv = 1;
            }
        }
        int is_add_sn = strncmp(node->value, "_ltng_add_sn", 12) == 0;
        if (node->var_type == TYPE_STRING || node->var_type == TYPE_CHAR || node->var_type == TYPE_OBJECT || node->var_type == TYPE_NULL ||
                   is_add_sn) {
            pad(out, indent);
            fprintf(out, "_ltng_ds_set(&%s, %s);\n", node->name, node->value);
        } else {
            pad(out, indent);
            int _is_call_res = node->is_default || (strncmp(node->value, "({ char __ct", 12) == 0);
            if ((node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM)) {
                if (_is_call_res)
                    fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)atof(%s));\n", node->name, node->value);
                else {
                    int _rex_cap = (int)strlen(node->value ? node->value : "") + 64;
                    char *_rex = (char*)malloc(_rex_cap);
                    if (_rex && cg_rewrite_divmod(_rex, _rex_cap, node->value, 1, node->line, node->col))
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n", node->name, _rex);
                    else
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n", node->name, node->value);
                    free(_rex);
                }
            } else if (strchr(node->value, '.') && !_is_call_res) {
                {
                    int _rex_cap = (int)strlen(node->value ? node->value : "") + 64;
                    char *_rex = (char*)malloc(_rex_cap);
                    if (_rex && cg_rewrite_divmod(_rex, _rex_cap, node->value, 1, node->line, node->col))
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n", node->name, _rex);
                    else
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n", node->name, node->value);
                    free(_rex);
                }
            } else if (node->var_type == TYPE_BOOL) {
                if (_is_call_res)
                    fprintf(out, "_ltng_ds_set(&%s, %s);\n", node->name, node->value);
                else
                    fprintf(out, "_ltng_ds_set(&%s, (%s) ? \"true\" : \"false\");\n", node->name, node->value);
            } else {
                if (_is_call_res)
                    fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)atoll(%s));\n", node->name, node->value);
                else {
                    int _rex_cap = (int)strlen(node->value ? node->value : "") + 64;
                    char *_rex = (char*)malloc(_rex_cap);
                    if (_rex && cg_rewrite_divmod(_rex, _rex_cap, node->value, 0, node->line, node->col))
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)(%s));\n", node->name, _rex);
                    else
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)(%s));\n", node->name, node->value);
                    free(_rex);
                }
            }
        }
        /* Phase 2: sync LtngValue companion for dynamic scalar locals (is_expr decl path) */
        if (_decl_vv) {
            pad(out, indent);
            fprintf(out, "_ltng_vv_%s = _ltng_v_from_cstr_dyn(%s); (void)_ltng_vv_%s;\n", node->name, node->name, node->name);
        }
    } else if (node->var_type == TYPE_STRING && has_interpolation(node->value)) {
        int _decl_vv = 0;
        if (declare_here) {
            pad(out, indent);
            if (_is_captured) fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", node->name);
            else fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", node->name);
            pad(out, indent);
            fprintf(out, "_ltng_locals_track_slot(&%s);\n", node->name);
            if ((node->var_type == TYPE_NULL || node->var_type == TYPE_NUM) && g_codegen_in_function) {
                pad(out, indent);
                fprintf(out, "LtngValue _ltng_vv_%s = _ltng_v_null();\n", node->name);
                _decl_vv = 1;
            }
        }
        codegen_assign_interpolated(out, node->name, node->value, indent);
        if (_decl_vv) { pad(out, indent); fprintf(out, "_ltng_vv_%s = _ltng_v_from_cstr_dyn(%s); (void)_ltng_vv_%s;\n", node->name, node->name, node->name); }
    } else if ((node->var_type == TYPE_CHAR || node->var_type == TYPE_STRING) &&
               node->value[0] == '\0') {
        int _decl_vv = 0;
        if (declare_here) {
            pad(out, indent);
            if (_is_captured) fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", node->name);
            else fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", node->name);
            pad(out, indent);
            fprintf(out, "_ltng_locals_track_slot(&%s);\n", node->name);
            if ((node->var_type == TYPE_NULL || node->var_type == TYPE_NUM) && g_codegen_in_function) {
                pad(out, indent);
                fprintf(out, "LtngValue _ltng_vv_%s = _ltng_v_null();\n", node->name);
                _decl_vv = 1;
            }
        }
        pad(out, indent);
        fprintf(out, "%s[0] = '\\0';\n", node->name);
        if (_decl_vv) { pad(out, indent); fprintf(out, "_ltng_vv_%s = _ltng_v_from_cstr_dyn(%s); (void)_ltng_vv_%s;\n", node->name, node->name, node->name); }
    } else {
        int _decl_vv = 0;
        if (declare_here) {
            pad(out, indent);
            if (_is_captured) fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", node->name);
            else fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", node->name);
            pad(out, indent);
            fprintf(out, "_ltng_locals_track_slot(&%s);\n", node->name);
            if ((node->var_type == TYPE_NULL || node->var_type == TYPE_NUM) && g_codegen_in_function) {
                pad(out, indent);
                fprintf(out, "LtngValue _ltng_vv_%s = _ltng_v_null();\n", node->name);
                _decl_vv = 1;
            }
        }
        pad(out, indent);
        fprintf(out, "_ltng_ds_set(&%s, \"", node->name);
        if (node->var_type == TYPE_BOOL) {
            const char *bv = node->value;
            if (strcmp(bv, "1") == 0) write_c_string(out, "true");
            else if (strcmp(bv, "0") == 0) write_c_string(out, "false");
            else write_c_string(out, bool_to_str(bv));
        } else {
            /* INT/FLOAT literals are stored as-is, matching `set` (e.g. 3.14 stays "3.14"). */
            write_c_string(out, node->value);
        }
        fprintf(out, "\");\n");
        if (_decl_vv) { pad(out, indent); fprintf(out, "_ltng_vv_%s = _ltng_v_from_cstr_dyn(%s); (void)_ltng_vv_%s;\n", node->name, node->name, node->name); }
    }
}

static void __attribute__((unused)) resolve_typeof_str(char *out, const char *in, SymbolTable *table) {
    char *w = out;
    const char *p = in;
    while (*p) {
        if (*p == '<') {
            *w++ = '<';
            p++;
            while (*p && *p != '>') {
                *w++ = *p++;
            }
            if (*p == '>') {
                *w++ = '>';
                p++;
            }
        } else if (*p == '\\' && p[1] == '{' && p[2] == '(') {
            *w++ = '{';
            *w++ = '(';
            p += 3;
        } else if (*p == '{' && p[1] == '(') {
            const char *start = p + 2;
            const char *q = start;
            int pd = 0;
            while (*q) {
                if (*q == '(') pd++;
                else if (*q == ')') { if (pd == 0 && q[1] == '}') break; if (pd > 0) pd--; }
                q++;
            }
            if (*q == ')' && q[1] == '}' && strncmp(start, "typeof(", 7) == 0) {
                const char *arg_start = start + 7;
                const char *arg_end = q - 1; /* points to ')' before '}' but typeof arg ends before final ')' */
                int arg_len = (int)(arg_end - arg_start);
                if (arg_len < 0) arg_len = 0;
                char *argname = (char*)malloc((size_t)arg_len + 1);
                if (!argname) { p = q + 2; continue; }
                memcpy(argname, arg_start, arg_len);
                argname[arg_len] = '\0';
                char *margname = (char*)malloc((size_t)arg_len + 16);
                if (!margname) { free(argname); p = q + 2; continue; }
                mangle_name(argname, margname, (size_t)arg_len + 16);
                const char *type_str = "unknown";
                int found = 0;

                for (int i = 0; i < table->count && !found; i++) {
                    char *mv = mangle_name_alloc(table->vars[i].name);
                    int match = (strcmp(mv, margname) == 0 || strcmp(table->vars[i].name, argname) == 0);
                    free(mv);
                    if (match) {
                        switch (table->vars[i].type) {
                            case TYPE_INT: type_str = "int"; break;
                            case TYPE_NUM: type_str = "num"; break;
                            case TYPE_FLOAT: type_str = "float"; break;
                            case TYPE_STRING: type_str = "string"; break;
                            case TYPE_CHAR: type_str = "string"; break;
                            case TYPE_BOOL: type_str = "bool"; break;
                            case TYPE_OBJECT: type_str = "object"; break;
                            case TYPE_NULL: type_str = "null"; break;
                            default: type_str = "unknown"; break;
                        }
                        found = 1;
                    }
                }
                const char *ts = type_str;
                while (*ts) *w++ = *ts++;
                free(argname); free(margname);
                p = q + 2;
            } else {
                *w++ = '{'; *w++ = '(';
                p = start;
            }
        } else {
            *w++ = *p++;
        }
    }
    *w = '\0';
}


static int _cg_outer_cmp_after_stmt(const char *v) {
    /* find last "})" and check if a comparison/logical op follows */
    const char *last = NULL;
    const char *p = v;
    while ((p = strstr(p, "})")) != NULL) { last = p; p += 2; }
    if (!last) return 0;
    p = last + 2;
    if (strstr(p, "==") || strstr(p, "!=") || strstr(p, "<=") || strstr(p, ">=") || strstr(p, "&&") || strstr(p, "||")) return 1;
    /* check for spaced < > not arrows/shifts */
    for (; *p; p++) {
        if (p[0]==' ' && p[1]=='<' && p[2]==' ') return 1;
        if (p[0]==' ' && p[1]=='>' && p[2]==' ' && p[1+1+1] != '>') return 1;
    }
    return 0;
}
static void codegen_write(FILE *out, ASTNode *node, SymbolTable *table, int indent) {
    int _warn = (node->type == NODE_WARN);
    if (!node->is_expr && !node->is_variable && node->is_default && node->value[0] == '\0') {
        pad(out, indent);
        fprintf(out, "printf(\"\\n\");\n");
        return;
    }
    if (node->is_expr) {
        /* expression result (string or computed) */
        if (node->var_type == TYPE_STRING || node->var_type == TYPE_OBJECT || node->var_type == TYPE_CHAR ||
            strstr(node->value, "_ltng_add_sn") == node->value) {
            pad(out, indent);
            if (_warn)
                fprintf(out, "{ const char *__ws = %s; _ltng_objh *__wo = _ltng_objh_unbox(__ws); if(__wo){ fprintf(stderr,\"Warning: object\\n\"); } else { fprintf(stderr,\"Warning: %%s\\n\", __ws ? __ws : \"\"); } }\n", node->value);
            else if (node->write_no_nl)
                fprintf(out, "{ const char *__ws = %s; _ltng_objh *__wo = _ltng_objh_unbox(__ws); if(__wo){ printf(\"object\"); } else { printf(\"%%s\", __ws ? __ws : \"\"); } }\n", node->value);
            else
                fprintf(out, "{ const char *__ws = %s; _ltng_objh *__wo = _ltng_objh_unbox(__ws); if(__wo){ printf(\"object\\n\"); } else { printf(\"%%s\\n\", __ws ? __ws : \"\"); } }\n", node->value);
        } else if (node->var_type == TYPE_BOOL && !(node->value && strchr(node->value,'?')) &&
                   !(node->value && (strchr(node->value,'+') || strchr(node->value,'*') || strchr(node->value,'/') || strchr(node->value,'%')))) {
            pad(out, indent);
            fprintf(out, node->write_no_nl ? "printf(\"%%s\", (%s) ? \"true\" : \"false\");\n" : "printf(\"%%s\\n\", (%s) ? \"true\" : \"false\");\n", node->value);
        } else if (node->is_expr && node->value && strstr(node->value,"({") &&
                   _cg_outer_cmp_after_stmt(node->value) &&
                   (strrchr(node->value,'}') == NULL || strchr(strrchr(node->value,'}'), '?') == NULL)) {
            pad(out, indent);
            fprintf(out, node->write_no_nl ? "printf(\"%%s\", (%s) ? \"true\" : \"false\");\n" : "printf(\"%%s\\n\", (%s) ? \"true\" : \"false\");\n", node->value);
        } else if (node->is_expr && node->value && !strstr(node->value,"({") &&
                   (!strchr(node->value,'?') || strstr(node->value,"&&") || strstr(node->value,"||")) && !strchr(node->value,'+') && !strchr(node->value,'*') && !strchr(node->value,'/') && !strchr(node->value,'%') &&
                   ((node->value[0]=='!' && node->value[1]!='=' && node->value[1]!='\0') ||
                    strstr(node->value,"&&") || strstr(node->value,"||") ||
                    (strstr(node->value,"strcmp(") && (strstr(node->value,"== 0") || strstr(node->value,"!= 0"))) ||
                    strstr(node->value,"==") || strstr(node->value,"!=") ||
                    strstr(node->value,"<=") || strstr(node->value,">=") ||
                    ((strstr(node->value," < ") || (strstr(node->value," > ") && !strstr(node->value,"->"))) && !strstr(node->value,"<<") && !strstr(node->value,">>")))) {
            pad(out, indent);
            fprintf(out, node->write_no_nl ? "printf(\"%%s\", (%s) ? \"true\" : \"false\");\n" : "printf(\"%%s\\n\", (%s) ? \"true\" : \"false\");\n", node->value);
        } else if (node->is_expr && node->value && node->var_type == TYPE_INT && !strchr(node->value,'?') &&
                   (strstr(node->value,")) == (") || strstr(node->value,")) != (") || strstr(node->value,")) < (") || strstr(node->value,")) > (") || strstr(node->value,")) <= (") || strstr(node->value,")) >= ("))) {
            pad(out, indent);
            fprintf(out, node->write_no_nl ? "printf(\"%%s\", (%s) ? \"true\" : \"false\");\n" : "printf(\"%%s\\n\", (%s) ? \"true\" : \"false\");\n", node->value);
        } else if (node->var_type == TYPE_INT || (node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM) || node->var_type == TYPE_NUM) {
            pad(out, indent);
            if ((node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM)) {
                int _rex_cap = (int)strlen(node->value ? node->value : "") + 64;
                char *_rex = (char*)malloc(_rex_cap);
                if (_rex && cg_rewrite_divmod(_rex, _rex_cap, node->value, 1, node->line, node->col))
                    fprintf(out, node->write_no_nl ? "printf(\"%%g\", (double)(%s));\n" : "printf(\"%%g\\n\", (double)(%s));\n", _rex);
                else
                    fprintf(out, node->write_no_nl ? "printf(\"%%g\", (double)(%s));\n" : "printf(\"%%g\\n\", (double)(%s));\n", node->value);
                free(_rex);
            } else {
                int _rex_cap = (int)strlen(node->value ? node->value : "") + 64;
                char *_rex = (char*)malloc(_rex_cap);
                if (_rex && cg_rewrite_divmod(_rex, _rex_cap, node->value, 0, node->line, node->col))
                    fprintf(out, node->write_no_nl ? "printf(\"%%lld\", (long long)(%s));\n" : "printf(\"%%lld\\n\", (long long)(%s));\n", _rex);
                else
                    fprintf(out, node->write_no_nl ? "printf(\"%%lld\", (long long)(%s));\n" : "printf(\"%%lld\\n\", (long long)(%s));\n", node->value);
                free(_rex);
            }
        } else if (node->var_type == TYPE_BOOL) {
            pad(out, indent);
            fprintf(out, node->write_no_nl ? "printf(\"%%s\", (%s) ? \"true\" : \"false\");\n" : "printf(\"%%s\\n\", (%s) ? \"true\" : \"false\");\n", node->value);
        } else if (node->var_type == TYPE_ARRAY) {
            pad(out, indent);
            fprintf(out, "{ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ for(int __wi=0;__wi<__ah->len;__wi++){ if(__wi) printf(\", \"); printf(\"%%s\", _ltng_arr_get(__ah->d,__ah->len,__wi)); } _ltng_ah_free(__ah); } printf(\"\\n\"); }\n", node->value);
        } else {
            pad(out, indent);
            fprintf(out, "{ const char *__ws = %s; _ltng_objh *__wo = _ltng_objh_unbox(__ws); if(__wo){ printf(\"object\\n\"); } else { printf(\"%%s\\n\", __ws ? __ws : \"\"); } }\n", node->value);
        }
        return;
    }
    if (node->is_variable) {
        /* Check if variable is an array - print elements joined by ", " */
        if (table) {
            for (int i = 0; i < table->count; i++) {
                if (strcmp(table->vars[i].name, node->name) == 0 && table->vars[i].type == TYPE_ARRAY) {
                    pad(out, indent);
                    fprintf(out, "{ for (int __wi = 0; __wi < %s__ah->len; __wi++) { if (__wi) printf(\", \"); printf(\"%%s\", _ltng_arr_get(%s__ah->d,%s__ah->len,__wi)); } printf(\"\\n\"); }\n",
                        node->name, node->name, node->name);
                    return;
                }
            }
        }
        pad(out, indent);
        fprintf(out, "{ const char *__ws = %s; _ltng_objh *__wo = _ltng_objh_unbox(__ws); if(__wo){ printf(\"object\\n\"); } else { printf(\"%%s\\n\", __ws ? __ws : \"\"); } }\n", node->name);
        return;
    }
    /* literal */
    if (has_interpolation(node->value)) {
        codegen_write_interpolated(out, node->value, indent, node->write_no_nl);
    } else {
        pad(out, indent);
        if (_warn) {
            if (node->write_no_nl)
                fprintf(out, "fprintf(stderr, \"Warning: %%s\", \"");
            else
                fprintf(out, "fprintf(stderr, \"Warning: %%s\\n\", \"");
        } else {
            if (node->write_no_nl)
                fprintf(out, "printf(\"%%s\", \"");
            else
                fprintf(out, "printf(\"%%s\\n\", \"");
        }
        write_c_string(out, node->value);
        fprintf(out, "\");\n");
    }
    /* Phase 2: sync LtngValue companion on scalar set for dynamic locals */
    if ((node->var_type == TYPE_NULL || node->var_type == TYPE_NUM) && g_codegen_in_function && node->name && node->name[0]) {
        char *_m = mangle_name_alloc(node->name);
        int _is_param = (codegen_table && _m) ? symbol_table_is_param(codegen_table, _m) : 0;
        free(_m);
        (void)g_codegen_all_fns;
        if (!_is_param) {
            pad(out, indent);
            fprintf(out, "_ltng_vv_%s = _ltng_v_from_cstr_dyn(%s); (void)_ltng_vv_%s;\n", node->name, node->name, node->name);
        }
    }
}

static void codegen_read(FILE *out, ASTNode *node, int indent) {
    pad(out, indent);
    fprintf(out, "{ fflush(stdout); char *_rb=NULL; size_t _rc=0; ssize_t _rn=getline(&_rb,&_rc,stdin); if(_rn>=0){ while(_rn>0 && (_rb[_rn-1]=='\\n' || _rb[_rn-1]=='\\r')) _rb[--_rn]='\\0'; ");
    if (node->var_type == TYPE_INT || (node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM) || node->var_type == TYPE_NUM) {
        fprintf(out, "if(!_ltng_is_num_str(_rb)){ fprintf(stderr,\"Error: expected integer input for '%s'\\\\n\",_rb); free(_rb); exit(1);} _ltng_ds_setfmt(&%s,\"%%lld\",(long long)atoll(_rb)); ",
            node->name, node->name);
    } else if (node->var_type == TYPE_BOOL) {
        fprintf(out, "_ltng_ds_set(&%s,(strcmp(_rb,\"true\")==0||strcmp(_rb,\"t\")==0)?\"true\":\"false\"); ",
            node->name);
    } else {
        fprintf(out, "_ltng_ds_set(&%s,_rb); ", node->name);
    }
    fprintf(out, "} if(_rb) free(_rb); }\n");
}

static void cg_fprint_cstr_escaped(FILE *out, const char *s) {
    for (const unsigned char *p = (const unsigned char*)(s ? s : ""); *p; p++) {
        if (*p == '\\' || *p == '"') { fputc('\\', out); fputc(*p, out); }
        else if (*p == '\n') { fputs("\\n", out); }
        else if (*p == '\r') { fputs("\\r", out); }
        else if (*p == '\t') { fputs("\\t", out); }
        else fputc(*p, out);
    }
}

static void codegen_set(FILE *out, ASTNode *node, int indent) {
    /* Object computed bracket property set: set o[k] = expr */
    if (node->type == NODE_SET && node->obj_key_expr && node->obj_key_expr[0]) {
        ObjSchema *_ksc = node->obj_key_ambig_param ? NULL : obj_lookup(node->name);
        pad(out, indent);
        if (_ksc) {
            fprintf(out, "{ _ltng_objh *__roh=_ltng_objh_unbox(%s); _ltng_objh *__oh=__roh?__roh:_ltng_objh_new(%d); if(!__roh){ ", node->name, _ksc->count);
            for (int _oi=0; _oi<_ksc->count; _oi++) {
                char *_fv = obj_resolve_field_alloc(node->name, _ksc->fields[_oi].name);
                fprintf(out, "_ltng_objh_set(__oh, \"%s\", %s ? %s : \"\"); ", _ksc->fields[_oi].name, _fv, _fv);
                free(_fv);
            }
            fprintf(out, "} ");
            if (node->var_type == TYPE_INT) {
                fprintf(out, "_ltng_objh_setv(__oh, (%s)?(%s):\"\", _ltng_v_int((long long)(%s))); ", node->obj_key_expr, node->obj_key_expr, node->value);
            } else if (node->var_type == TYPE_FLOAT) {
                fprintf(out, "_ltng_objh_setv(__oh, (%s)?(%s):\"\", _ltng_v_float((double)(%s))); ", node->obj_key_expr, node->obj_key_expr, node->value);
            } else if (node->var_type == TYPE_NUM) {
                fprintf(out, "_ltng_objh_setv(__oh, (%s)?(%s):\"\", _ltng_v_num((double)(%s))); ", node->obj_key_expr, node->obj_key_expr, node->value);
            } else if (node->var_type == TYPE_BOOL) {
                fprintf(out, "_ltng_objh_setv(__oh, (%s)?(%s):\"\", _ltng_v_bool((%s)?1:0)); ", node->obj_key_expr, node->obj_key_expr, node->value);
            } else {
                fprintf(out, "char *__krhs = (%s); _ltng_objh_set(__oh, (%s)?(%s):\"\", __krhs?__krhs:\"\"); ", node->value, node->obj_key_expr, node->obj_key_expr);
            }
            for (int _oi=0; _oi<_ksc->count; _oi++) {
                char *_fv = obj_resolve_field_alloc(node->name, _ksc->fields[_oi].name);
                fprintf(out, "_ltng_ds_set(&%s, _ltng_objh_get(__oh, \"%s\")); ", _fv, _ksc->fields[_oi].name);
                free(_fv);
            }
            fprintf(out, "}\n");
        } else {
            int _rhs_is_str = (node->var_type == TYPE_STRING || node->var_type == TYPE_CHAR || node->var_type == TYPE_NULL ||
                (node->value && (strncmp(node->value, "_ltng_add_sn(", 13) == 0 || strncmp(node->value, "_ltng_concat_dyn(", 18) == 0)));
            pad(out, indent);
            fprintf(out, "{ const char *__kk0 = (const char*)(%s); const char *__kky = __kk0 ? __kk0 : \"\"; ", node->obj_key_expr);
            if (_rhs_is_str) {
                fprintf(out, "char *__krhs = (char*)(%s); ", node->value);
            } else if (node->var_type == TYPE_BOOL) {
                fprintf(out, "const char *__krhs = (%s) ? \"true\" : \"false\"; ", node->value);
            } else if (node->var_type == TYPE_INT) {
                fprintf(out, "const char *__krhs = _ltng_arena_dsfmt(\"%%lld\", (long long)(%s)); ", node->value);
            } else {
                fprintf(out, "const char *__krhs = _ltng_arena_dsfmt(\"%%g\", (double)(%s)); ", node->value);
            }
            fprintf(out, "_ltng_objh *__oh=_ltng_objh_unbox(%s); if(__oh){ _ltng_objh_set(__oh, __kky, __krhs?__krhs:\"\"); } else { _ltng_ah *__ah=_ltng_ah_unbox((const char*)(%s)); if(__ah){ char *__ke=NULL; double __kd=strtod(__kky,&__ke); int __num=(__ke!=__kky && *__ke=='\\0' && __kd<1e15 && __kd>-1e15); long long __i=__num?(long long)__kd:0; __i=(__i>0)?(__i-1):((__i<0)?((long long)__ah->len+__i):-1); if(__num && __i>=0 && __i<__ah->len){ _ltng_arr_set_elem_s(__ah->d,(int)__i,__krhs?__krhs:\"\"); } } } }\n", node->name, node->name);
        }
        return;
    }
    /* No-schema object bracket property set: set o["key"] = expr */
    if (node->array_index && node->array_index[0] && node->type == NODE_SET) {
        int _rhs_is_str = (node->var_type == TYPE_STRING || node->var_type == TYPE_CHAR || node->var_type == TYPE_NULL ||
            (node->value && (strncmp(node->value, "_ltng_add_sn(", 13) == 0 || strncmp(node->value, "_ltng_concat_dyn(", 18) == 0)));
        pad(out, indent);
        fprintf(out, "{ _ltng_objh *__oh=_ltng_objh_unbox(%s); if(__oh){ ", node->name);
        if (_rhs_is_str) {
            fprintf(out, "char *__kr=(char*)(%s); _ltng_objh_set(__oh, \"", node->value);
            cg_fprint_cstr_escaped(out, node->array_index);
            fprintf(out, "\", __kr?__kr:\"\");");
        } else if (node->var_type == TYPE_INT) {
            fprintf(out, "_ltng_objh_setv(__oh, \"");
            cg_fprint_cstr_escaped(out, node->array_index);
            fprintf(out, "\", _ltng_v_int((long long)(%s)));", node->value);
        } else if (node->var_type == TYPE_FLOAT) {
            fprintf(out, "_ltng_objh_setv(__oh, \"");
            cg_fprint_cstr_escaped(out, node->array_index);
            fprintf(out, "\", _ltng_v_float((double)(%s)));", node->value);
        } else if (node->var_type == TYPE_NUM) {
            fprintf(out, "_ltng_objh_setv(__oh, \"");
            cg_fprint_cstr_escaped(out, node->array_index);
            fprintf(out, "\", _ltng_v_num((double)(%s)));", node->value);
        } else if (node->var_type == TYPE_BOOL) {
            fprintf(out, "_ltng_objh_setv(__oh, \"");
            cg_fprint_cstr_escaped(out, node->array_index);
            fprintf(out, "\", _ltng_v_bool((%s)?1:0));", node->value);
        } else {
            fprintf(out, "char *__kr=(char*)(%s); _ltng_objh_set(__oh, \"", node->value);
            cg_fprint_cstr_escaped(out, node->array_index);
            fprintf(out, "\", __kr?__kr:\"\");");
        }
        fprintf(out, " } }\n");
        return;
    }
    if (node->var_type == TYPE_ARRAY) {
        char *arrname = _ltng_cfmt("%s__ah->d", node->name ? node->name : "");
        if (node->is_expr && node->array_elem_count == 0) {
            /* Reassign from array-returning expression (ah handle). */
            pad(out, indent);
            fprintf(out, "_ltng_arr_clear(%s, &%s__ah->len);\n", arrname, node->name);
            pad(out, indent);
            fprintf(out, "{ _ltng_ah *__ah = _ltng_ah_unbox(%s); if (__ah) { _ltng_arr_copy(__ah->d, &%s, &%s__ah->len, &%s__ah->cap, __ah->len); } }\n",
                node->value, arrname, node->name, node->name);
            free(arrname);
            return;
        }
        if (!node->is_expr) {
            /* Reassign array literal: clear existing elements and push new ones */
            pad(out, indent);
            fprintf(out, "_ltng_arr_clear(%s, &%s__ah->len);\n", arrname, node->name);
            const char *val = node->value;
            int elem_idx = 0;
            while (*val && elem_idx < node->array_elem_count) {
                if (*val == '|') val++;
                const char *end = val;
                while (*end && !(*end == '|' && *(end+1) != '|')) { if (*end == '|' && *(end+1) == '|') { end += 2; continue; } end++; }
                int vlen = (int)(end - val);
                pad(out, indent);
                if (vlen > 0 && val[0] == '\x01') {
                    fprintf(out, "_ltng_arr_push(&%s, &%s__ah->len, &%s__ah->cap, %.*s);\n",
                        arrname, node->name, node->name, vlen - 1, val + 1);
                } else {
                    fprintf(out, "_ltng_arr_push(&%s, &%s__ah->len, &%s__ah->cap, \"",
                        arrname, node->name, node->name);
                    for (int i = 0; i < vlen; i++) {
                        if (val[i] == '"' || val[i] == '\\') fputc('\\', out);
                        fputc(val[i], out);
                    }
                    fprintf(out, "\");\n");
                }
                val = end;
                elem_idx++;
            }
            return;
        }
    }
    if (node->var_type == TYPE_OBJECT && !node->is_expr) {
        ObjSchema *sc = obj_lookup(node->name);
        if (sc) {
            int need_field_decl = !obj_fields_were_declared(node->name);
            pad(out, indent);
            fprintf(out, "_ltng_ds_set(&%s, \"", node->name);
            { const char *v=sc->default_val; for(;*v;v++){ if(*v=='\\'||*v=='"') fputc('\\',out); if(*v=='\n'){fputs("\\n",out);} else if(*v=='\t'){fputs("\\t",out);} else fputc(*v,out);} }
            fprintf(out, "\");\n");
            cg_emit_object_fields(out, node->name, sc, indent, need_field_decl);
            if (need_field_decl) mark_obj_fields_declared(node->name);
        } else {
            pad(out, indent);
            fprintf(out, "_ltng_ds_set(&%s, \"\");\n", node->name);
        }
        return;
    }
    if (node->is_expr) {
        int is_add_sn = strncmp(node->value, "_ltng_add_sn", 12) == 0;
        if (node->var_type == TYPE_STRING || node->var_type == TYPE_CHAR || node->var_type == TYPE_OBJECT || node->var_type == TYPE_NULL ||
                   is_add_sn) {
            pad(out, indent);
            fprintf(out, "_ltng_ds_set(&%s, %s);\n",
                node->name, node->value);
        } else {
            pad(out, indent);
            int _is_call_res = node->is_default || (strncmp(node->value, "({ char __ct", 12) == 0);
            if ((node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM)) {
                if (_is_call_res)
                    fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)atof(%s));\n", node->name, node->value);
                else {
                    int _rex_cap = (int)strlen(node->value ? node->value : "") + 64;
                    char *_rex = (char*)malloc(_rex_cap);
                    if (_rex && cg_rewrite_divmod(_rex, _rex_cap, node->value, 1, node->line, node->col))
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n", node->name, _rex);
                    else
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n", node->name, node->value);
                    free(_rex);
                }
            } else if (strchr(node->value, '.') && !_is_call_res) {
                {
                    int _rex_cap = (int)strlen(node->value ? node->value : "") + 64;
                    char *_rex = (char*)malloc(_rex_cap);
                    if (_rex && cg_rewrite_divmod(_rex, _rex_cap, node->value, 1, node->line, node->col))
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n", node->name, _rex);
                    else
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n", node->name, node->value);
                    free(_rex);
                }
            } else if (node->var_type == TYPE_BOOL) {
                if (_is_call_res)
                    fprintf(out, "_ltng_ds_set(&%s, %s);\n", node->name, node->value);
                else
                    fprintf(out, "_ltng_ds_set(&%s, (%s) ? \"true\" : \"false\");\n", node->name, node->value);
            } else {
                if (_is_call_res)
                    fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)atoll(%s));\n", node->name, node->value);
                else {
                    int _rex_cap = (int)strlen(node->value ? node->value : "") + 64;
                    char *_rex = (char*)malloc(_rex_cap);
                    if (_rex && cg_rewrite_divmod(_rex, _rex_cap, node->value, 0, node->line, node->col))
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)(%s));\n", node->name, _rex);
                    else
                        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)(%s));\n", node->name, node->value);
                    free(_rex);
                }
            }
        }
    } else if ((node->var_type == TYPE_STRING || node->var_type == TYPE_CHAR || node->var_type == TYPE_NULL) && has_interpolation(node->value)) {
        codegen_assign_interpolated(out, node->name, node->value, indent);
    } else {
        pad(out, indent);
        fprintf(out, "_ltng_ds_set(&%s, \"", node->name);
        if ((node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM)) {
            char *buf = _ltng_cfmt("%g", atof(node->value));
            if(buf){ write_c_string(out, buf); free(buf); }
        } else if (node->var_type == TYPE_BOOL) {
            write_c_string(out, bool_to_str(node->value));
        } else {
            write_c_string(out, node->value);
        }
        fprintf(out, "\");\n");
    }
}

static void codegen_statement(FILE *out, ASTNode *node, SymbolTable *table, int indent);
static void emit_block(FILE *out, ASTNode *node, SymbolTable *table, int indent);
static void codegen_assign(FILE *out, ASTNode *node, int indent);
static void codegen_set(FILE *out, ASTNode *node, int indent);
static void codegen_write(FILE *out, ASTNode *node, SymbolTable *table, int indent);
static void codegen_read(FILE *out, ASTNode *node, int indent);
static void codegen_if(FILE *out, ASTNode *node, SymbolTable *table, int indent, int is_first);
static void codegen_while(FILE *out, ASTNode *node, SymbolTable *table, int indent);
static void codegen_do_while(FILE *out, ASTNode *node, SymbolTable *table, int indent);
static void codegen_for(FILE *out, ASTNode *node, SymbolTable *table, int indent);
static void codegen_switch(FILE *out, ASTNode *node, SymbolTable *table, int indent);

/* Find a function definition by emitted C name among all program functions. */
static ASTNode *cg_find_fn_by_cname(const char *cname) {
    for (ASTNode *fn = g_codegen_program_fns; fn; fn = fn->next) {
        if (strcmp(fn->name, cname) == 0) return fn;
    }
    return NULL;
}

/* Emit the C string expression for a single call argument. */
static void emit_arg_expr(FILE *out, ASTNode *a, int native_array) {
    if (a->var_type == TYPE_ARRAY && a->value[0] != '\0') {
        if (native_array) {
            if (a->is_variable)
                fprintf(out, "_ltng_v_array(_ltng_ah_new_copy(%s__ah->d, %s__ah->len, %s__ah->cap))", a->value, a->value, a->value);
            else
                fprintf(out, "_ltng_v_array(_ltng_ah_unbox(%s))", a->value);
        } else {
            if (a->is_variable)
                fprintf(out, "_ltng_v_from_cstr(_ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap))", a->value, a->value, a->value);
            else
                fprintf(out, "_ltng_v_from_cstr(%s)", a->value);
        }
    } else if (a->var_type == TYPE_STRING && a->value[0] == '"') {
        if (strstr(a->value, "{(") != NULL) {
            const char *_sv = a->value;
            size_t _sl = strlen(_sv);
            const char *_raw = _sv; size_t _rl = _sl;
            if (_sl >= 2 && _sv[0] == '"' && _sv[_sl-1] == '"') { _raw = _sv + 1; _rl = _sl - 2; }
            char *_tmp = (char*)malloc(_rl + 1);
            if (_tmp) {
                memcpy(_tmp, _raw, _rl); _tmp[_rl] = 0;
                char *_iexpr = ltng_build_interp_expr(_tmp, codegen_table);
                free(_tmp);
                if (_iexpr) { fprintf(out, "_ltng_v_from_cstr(%s)", _iexpr); free(_iexpr); }
                else { fprintf(out, "_ltng_v_string(%s)", a->value); }
            } else {
                fprintf(out, "_ltng_v_string(%s)", a->value);
            }
        } else {
            fprintf(out, "_ltng_v_string(%s)", a->value);
        }
    } else if (a->is_variable && a->value[0] != '\0') {
        ObjSchema *_osc = obj_lookup(a->value);
        if (_osc) {
            fprintf(out, "({ _ltng_objh *__oh=_ltng_objh_new(%d);", _osc->count);
            for(int _oi=0; _oi<_osc->count; _oi++){
                char *_fv = obj_resolve_field_alloc(a->value, _osc->fields[_oi].name);
                if (_osc->fields[_oi].type == TYPE_OBJECT) {
                    ObjSchema *_sub = obj_lookup(_fv);
                    if (_sub) {
                        fprintf(out, " { _ltng_objh *__sh=_ltng_objh_new(%d);", _sub->count);
                        for(int _si=0; _si<_sub->count; _si++){
                            char *_sf = obj_resolve_field_alloc(_fv, _sub->fields[_si].name);
                            fprintf(out, " _ltng_objh_set(__sh,\"%s\",%s?%s:\"\");", _sub->fields[_si].name, _sf, _sf);
                            free(_sf);
                        }
                        fprintf(out, " char *__sb=_ltng_objh_box(__sh); _ltng_objh_set(__oh,\"%s\",__sb); }", _osc->fields[_oi].name);
                    } else {
                        fprintf(out, " _ltng_objh_set(__oh,\"%s\",%s?%s:\"\");", _osc->fields[_oi].name, _fv, _fv);
                    }
                } else {
                    fprintf(out, " _ltng_objh_set(__oh,\"%s\",%s?%s:\"\");", _osc->fields[_oi].name, _fv, _fv);
                }
                free(_fv);
            }
            fprintf(out, " _ltng_v_from_cstr(_ltng_objh_box(__oh)); })");
        } else {
        /* Box based on known static type; unknown/NUM uses dynamic inference to preserve runtime tag. */
        if (a->var_type == TYPE_INT)
            fprintf(out, "_ltng_v_int((long long)atoll(%s ? %s : \"0\"))", a->value, a->value);
        else if (a->var_type == TYPE_FLOAT)
            fprintf(out, "_ltng_v_float(atof(%s ? %s : \"0\"))", a->value, a->value);
        else if (a->var_type == TYPE_BOOL)
            fprintf(out, "_ltng_v_bool((%s && (strcmp(%s,\"true\")==0||strcmp(%s,\"1\")==0))?1:0)", a->value, a->value, a->value);
        else if (a->var_type == TYPE_STRING || a->var_type == TYPE_CHAR)
            fprintf(out, "_ltng_v_string(%s ? %s : \"\")", a->value, a->value);
        else
            fprintf(out, "_ltng_v_from_cstr_dyn(%s)", a->value);
        }
    } else if ((a->var_type == TYPE_STRING || a->var_type == TYPE_OBJECT || a->var_type == TYPE_CHAR) && a->value[0] != '\0') {
        fprintf(out, "_ltng_v_string(%s)", a->value);
    } else if (a->var_type == TYPE_BOOL && a->value[0] != '\0') {
        fprintf(out, "_ltng_v_bool((%s)?1:0)", a->value);
    } else if (a->value[0] == '\0') {
        fputs("_ltng_v_null()", out);
    } else {
        if (a->var_type == TYPE_INT) {
            fprintf(out, "_ltng_v_int((long long)(%s))", a->value);
        } else if (a->var_type == TYPE_FLOAT) {
            fprintf(out, "_ltng_v_float((double)(%s))", a->value);
        } else if (a->var_type == TYPE_NUM) {
            fprintf(out, "_ltng_v_num((double)(%s))", a->value);
        } else {
            const char *_v = a->value;
            const char *_inner = NULL;
            if (strncmp(_v, "atof(", 5) == 0) _inner = _v + 5;
            else if (strncmp(_v, "atoll(", 6) == 0) _inner = _v + 6;
            else if (strncmp(_v, "(double)atoll(", 14) == 0) _inner = _v + 14;
            if (_inner) {
                const char *_end = _inner;
                while (*_end && (((*_end>='a'&&*_end<='z')||(*_end>='A'&&*_end<='Z')||(*_end>='0'&&*_end<='9')||*_end=='_'))) _end++;
                if (_end > _inner && *_end == ')' && _end[1] == '\0') {
                    fprintf(out, "_ltng_v_from_cstr_dyn(%.*s)", (int)(_end - _inner), _inner);
                } else {
                    fprintf(out, "_ltng_v_num((double)(%s))", a->value);
                }
            } else {
                fprintf(out, "_ltng_v_num((double)(%s))", a->value);
            }
        }
    }
}

static int _cg_call_param_is_array(const char *cname, int idx) {
    ASTNode *fn = cg_find_fn_by_cname(cname);
    if (!fn) return 0;
    int i = 0;
    for (ASTNode *p = fn->params; p; p = p->next, i++) {
        if (i == idx) return p->var_type == TYPE_ARRAY;
    }
    return 0;
}
static int _cg_call_returns_array(const char *cname) {
    ASTNode *fn = cg_find_fn_by_cname(cname);
    if (!fn) return 0;
    return fn->return_type == TYPE_ARRAY;
}

/* Emit ", <arg>" for every argument in the chain. */
static void emit_arg_list(FILE *out, ASTNode *args, const char *callee_cname, int native) {
    int i = 0;
    for (ASTNode *a = args; a; a = a->next, i++) {
        fputs(", ", out);
        int na = native ? _cg_call_param_is_array(callee_cname, i) : 0;
        emit_arg_expr(out, a, na);
    }
}

/* Emit a complete call expression, adding the hidden variadic rest
   count/array arguments for direct calls to variadic functions. */
static void emit_call_expr(FILE *out, ASTNode *call) {
    int cline = call->line > 0 ? call->line : 1;
    int ccol = call->col > 0 ? call->col : 1;
    if (strcmp(call->name, "__ltng_indirect") == 0) {
        int argc = 0;
        for (ASTNode *a = call->args; a; a = a->next) argc++;
        fprintf(out, "_ltng_v_cstr(__ltng_call_indirect(%s, _ltng_v_null(), %d, %d, %d",
            call->for_var, cline, ccol, argc);
        emit_arg_list(out, call->args, NULL, 0);
        fputs("))", out);
        return;
    }
    ASTNode *fn = cg_find_fn_by_cname(call->name);
    if (fn && fn->is_variadic) {
        int restn = 0;
        for (ASTNode *a = call->rest_args; a; a = a->next) restn++;
        fprintf(out, "({ int __rn = 0; int __rc = %d; char **__rv = (char**)malloc(sizeof(char*) * (size_t)(__rc > 0 ? __rc : 1));",
            restn > 0 ? restn : 1);
        for (ASTNode *a = call->rest_args; a; a = a->next) {
            fputs(" { char *__av = _ltng_ds_fmt(\"%s\", _ltng_v_cstr(", out);
            emit_arg_expr(out, a, 0);
            fputs(")); if(__rn>=__rc){ __rc=__rc*2; __rv=(char**)realloc(__rv,sizeof(char*)*(size_t)__rc); } __rv[__rn++] = __av; }", out);
        }
        int _ret_arr = _cg_call_returns_array(call->name);
        if (_ret_arr)
            fprintf(out, " char *__rr = _ltng_ah_box(_ltng_v_ah(%s(_ltng_v_null(), %d, %d", call->name, cline, ccol);
        else
            fprintf(out, " char *__rr = (char*)_ltng_v_cstr(%s(_ltng_v_null(), %d, %d", call->name, cline, ccol);
        if (fn && fn->capture_count > 0) {
            for (int ci = 0; ci < fn->capture_count; ci++)
                fprintf(out, ", _ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s))", fn->captures[ci]);
        }
        emit_arg_list(out, call->args, call->name, 1);
        if (_ret_arr)
            fputs(", __rn, (const char**)__rv))); for(int _i=0;_i<__rn;_i++) free(__rv[_i]); free(__rv); __rr; })", out);
        else
            fputs(", __rn, (const char**)__rv)); for(int _i=0;_i<__rn;_i++) free(__rv[_i]); free(__rv); __rr; })", out);
        return;
    }
    int _ret_arr = _cg_call_returns_array(call->name);
    if (_ret_arr) {
        fprintf(out, "_ltng_ah_box(_ltng_v_ah(%s(_ltng_v_null(), %d, %d", call->name, cline, ccol);
        if (fn && fn->capture_count > 0) {
            for (int ci = 0; ci < fn->capture_count; ci++)
                fprintf(out, ", _ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s))", fn->captures[ci]);
        }
        emit_arg_list(out, call->args, call->name, 1);
        fputs(")))", out);
    } else {
        fprintf(out, "_ltng_v_cstr(%s(_ltng_v_null(), %d, %d", call->name, cline, ccol);
        if (fn && fn->capture_count > 0) {
            for (int ci = 0; ci < fn->capture_count; ci++)
                fprintf(out, ", _ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s))", fn->captures[ci]);
        }
        emit_arg_list(out, call->args, call->name, 1);
        fputs("))", out);
    }
}

static void codegen_if(FILE *out, ASTNode *node, SymbolTable *table, int indent, int is_first) {
    (void)table;
    if (is_first) {
        pad(out, indent);
        fprintf(out, "if (%s) {\n", node->value);
    } else {
        /* chained as else-if in NODE_IF or else body */
        pad(out, indent);
        fprintf(out, "if (%s) {\n", node->value);
    }
    if (node->body) emit_block(out, node->body, table, indent + 1);
    pad(out, indent);
    fprintf(out, "}");
    if (node->orelse) {
        if (node->orelse->type == NODE_IF) {
            fprintf(out, " else ");
            /* emit chained if on same conceptual level: write 'if (...) {' */
            fprintf(out, "if (%s) {\n", node->orelse->value);
            if (node->orelse->body) emit_block(out, node->orelse->body, table, indent + 1);
            pad(out, indent);
            fprintf(out, "}");
            /* recurse for further else chain */
            ASTNode *cur = node->orelse;
            while (cur->orelse) {
                if (cur->orelse->type == NODE_IF) {
                    cur = cur->orelse;
                    fprintf(out, " else if (%s) {\n", cur->value);
                    if (cur->body) emit_block(out, cur->body, table, indent + 1);
                    pad(out, indent);
                    fprintf(out, "}");
                } else {
                    fprintf(out, " else {\n");
                    if (cur->orelse->body) emit_block(out, cur->orelse->body, table, indent + 1);
                    pad(out, indent);
                    fprintf(out, "}");
                    break;
                }
            }
            fprintf(out, "\n");
            return;
        } else {
            fprintf(out, " else {\n");
            if (node->orelse->body) emit_block(out, node->orelse->body, table, indent + 1);
            pad(out, indent);
            fprintf(out, "}\n");
            return;
        }
    }
    fprintf(out, "\n");
}

static void codegen_while(FILE *out, ASTNode *node, SymbolTable *table, int indent) {
    int base = g_cleanup_count;
    ensure_loop_cap();
    if (g_loop_depth < g_loop_cap) g_loop_bases[g_loop_depth++] = base;
    pad(out, indent);
    fprintf(out, "_ltng_roots_push_frame(); _ltng_at_push_frame();\n");
    pad(out, indent);
    fprintf(out, "while (_ltng_arena_reset(), _ltng_at_reset_frame(), _ltng_roots_reset_frame(), (%s)) {\n", node->value);
    if (node->body) emit_block(out, node->body, table, indent + 1);
    pad(out, indent);
    fprintf(out, "}\n");
    pad(out, indent);
    fprintf(out, "_ltng_at_pop_frame(); _ltng_roots_pop_frame();\n");
    if (g_loop_depth > 0) g_loop_depth--;
}

static void codegen_do_while(FILE *out, ASTNode *node, SymbolTable *table, int indent) {
    int base = g_cleanup_count;
    ensure_loop_cap();
    if (g_loop_depth < g_loop_cap) g_loop_bases[g_loop_depth++] = base;
    pad(out, indent);
    fprintf(out, "_ltng_roots_push_frame(); _ltng_at_push_frame();\n");
    pad(out, indent);
    fprintf(out, "do {\n");
    if (node->body) emit_block(out, node->body, table, indent + 1);
    pad(out, indent);
    fprintf(out, "} while (_ltng_arena_reset(), _ltng_at_reset_frame(), _ltng_roots_reset_frame(), (%s));\n", node->value);
    pad(out, indent);
    fprintf(out, "_ltng_at_pop_frame(); _ltng_roots_pop_frame();\n");
    if (g_loop_depth > 0) g_loop_depth--;
}

static void codegen_for(FILE *out, ASTNode *node, SymbolTable *table, int indent) {
    (void)table;
    const char *var = node->name;
    const char *start = node->for_start;
    const char *end = node->for_end;
    const char *step = node->for_step;
    char op = node->for_step_op ? node->for_step_op : '+';
    int base = g_cleanup_count;
    ensure_loop_cap();
    if (g_loop_depth < g_loop_cap) g_loop_bases[g_loop_depth++] = base;
    /* Use a C for loop so that 'continue' jumps to the step expression */
    pad(out, indent);
    fprintf(out, "{\n");
    if (op == 'E') {
        /* for-each: iterate over array elements (0-based internal order) */
        static int fe_id = 0;
        int id = fe_id++;
        if (node->var_type == TYPE_ARRAY || node->array_elem_type == TYPE_ARRAY) {
            /* Jagged: unbox ah handle into data/len/cap, rebox after body */
            pad(out, indent + 1);
            fprintf(out, "_ltng_roots_push_frame();\n");
            pad(out, indent + 1);
            fprintf(out, "_ltng_at_push_frame();\n");
            pad(out, indent + 1);
            fprintf(out, "_ltng_ah *%s__ah = _ltng_ah_new(1);\n", var);
            pad(out, indent + 1);
            fprintf(out, "_ltng_at_track(&%s__ah);\n", var);
            pad(out, indent + 1);
            fprintf(out, "_ltng_roots_push_frame();\n");
            pad(out, indent + 1);
            fprintf(out, "_ltng_at_push_frame();\n");
            pad(out, indent + 1);
            fprintf(out, "for (int __fe_i%d = 0; __fe_i%d < %s__ah->len; __fe_i%d++, _ltng_at_reset_frame(), _ltng_roots_reset_frame()) {\n", id, id, start, id);
            pad(out, indent + 2);
            fprintf(out, "{ _ltng_ah *__ah = _ltng_ah_unbox(_ltng_arr_get(%s__ah->d, %s__ah->len, __fe_i%d)); _ltng_arr_clear(%s__ah->d, &%s__ah->len); if (__ah) { _ltng_arr_copy(__ah->d, &%s__ah->d, &%s__ah->len, &%s__ah->cap, __ah->len); } }\n",
                start, start, id, var, var, var, var, var);
            if (node->body) emit_block(out, node->body, table, indent + 2);
            pad(out, indent + 2);
            fprintf(out, "{ _ltng_ah *__nah = _ltng_ah_new_copy(%s__ah->d, %s__ah->len, %s__ah->cap); char *__nb = _ltng_ds_fmt(\"__ltng_ah:%%llu\", (unsigned long long)(uintptr_t)__nah); _ltng_arr_set_elem_s(%s__ah->d, __fe_i%d, __nb); free(__nb); }\n",
                var, var, var, start, id);
            pad(out, indent + 1);
            fprintf(out, "}\n");
            pad(out, indent + 1);
            fprintf(out, "_ltng_at_pop_frame();\n");
            pad(out, indent + 1);
            fprintf(out, "_ltng_roots_pop_frame();\n");
            pad(out, indent + 1);
            fprintf(out, "_ltng_at_pop_frame();\n");
            pad(out, indent + 1);
            fprintf(out, "_ltng_roots_pop_frame();\n");
            pad(out, indent);
            fprintf(out, "}\n");
            if (g_loop_depth > 0) g_loop_depth--;
            return;
        }
        pad(out, indent + 1);
        fprintf(out, "_ltng_roots_push_frame();\n");
        pad(out, indent + 1);
        fprintf(out, "_ltng_at_push_frame();\n");
        pad(out, indent + 1);
        fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", var);
        pad(out, indent + 1);
        fprintf(out, "_ltng_locals_track_slot(&%s);\n", var);
        pad(out, indent + 1);
        fprintf(out, "for (int __fe_i%d = 0; __fe_i%d < %s__ah->len; __fe_i%d++, _ltng_at_reset_frame(), _ltng_roots_reset_frame()) {\n", id, id, start, id);
        pad(out, indent + 2);
        fprintf(out, "_ltng_ds_set(&%s, _ltng_arr_get(%s__ah->d, %s__ah->len, __fe_i%d));\n",
            var, start, start, id);
        if (node->body) emit_block(out, node->body, table, indent + 2);
        pad(out, indent + 1);
        fprintf(out, "}\n");
        pad(out, indent + 1);
        fprintf(out, "_ltng_at_pop_frame();\n");
        pad(out, indent + 1);
        fprintf(out, "_ltng_roots_pop_frame();\n");
        pad(out, indent);
        fprintf(out, "}\n");
        if (g_loop_depth > 0) g_loop_depth--;
        return;
    }
    pad(out, indent + 1);
    fprintf(out, "_ltng_roots_push_frame();\n");
    pad(out, indent + 1);
    fprintf(out, "_ltng_at_push_frame();\n");
    pad(out, indent + 1);
    fprintf(out, "char *%s = _ltng_ds_new(\"0\");\n", var);
    pad(out, indent + 1);
    fprintf(out, "_ltng_locals_track_slot(&%s);\n", var);
    if (node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM) {
        pad(out, indent + 1);
        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n", var, start);
        pad(out, indent + 1);
        fprintf(out, "for (; _ltng_arena_reset(), ");
        if (op == '-' || op == '/') {
            fprintf(out, "(atof(%s) >= (double)(%s))", var, end);
        } else {
            fprintf(out, "(atof(%s) <= (double)(%s))", var, end);
        }
        fprintf(out, "; ");
        if (op == '+') {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", atof(%s) + (double)(%s))", var, var, step);
        } else if (op == '-') {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", atof(%s) - (double)(%s))", var, var, step);
        } else if (op == '*') {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", atof(%s) * (double)(%s))", var, var, step);
        } else if (op == '/') {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", _LTNG_DIV_D(atof(%s), (double)(%s), %d, %d))", var, var, step, node->line, node->col);
        } else {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", atof(%s) + (double)(%s))", var, var, step);
        }
        fprintf(out, ", _ltng_at_reset_frame(), _ltng_roots_reset_frame()) {\n");
    } else {
        pad(out, indent + 1);
        fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)(%s));\n", var, start);
        pad(out, indent + 1);
        fprintf(out, "for (; _ltng_arena_reset(), ");
        /* Division and subtraction step downward; others step upward */
        if (op == '-' || op == '/') {
            fprintf(out, "((long long)atoll(%s) >= (long long)(%s))", var, end);
        } else {
            fprintf(out, "((long long)atoll(%s) <= (long long)(%s))", var, end);
        }
        fprintf(out, "; ");
        if (op == '+') {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)atoll(%s) + (long long)(%s))", var, var, step);
        } else if (op == '-') {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)atoll(%s) - (long long)(%s))", var, var, step);
        } else if (op == '*') {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)atoll(%s) * (long long)(%s))", var, var, step);
        } else if (op == '/') {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", _LTNG_DIV_LL((long long)atoll(%s), (long long)(%s), %d, %d))", var, var, step, node->line, node->col);
        } else {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)atoll(%s) + (long long)(%s))", var, var, step);
        }
        fprintf(out, ", _ltng_at_reset_frame(), _ltng_roots_reset_frame()) {\n");
    }
    if (node->body) emit_block(out, node->body, table, indent + 2);
    pad(out, indent + 1);
    fprintf(out, "}\n");
    pad(out, indent + 1);
    fprintf(out, "_ltng_at_pop_frame();\n");
    pad(out, indent + 1);
    fprintf(out, "_ltng_roots_pop_frame();\n");
    pad(out, indent);
    fprintf(out, "}\n");
    if (g_loop_depth > 0) g_loop_depth--;
}

static void codegen_switch(FILE *out, ASTNode *node, SymbolTable *table, int indent) {
    /* switch implemented as a plain if / else-if chain (no do/while wrapper, no break inside cases) */
    int first = 1;
    for (ASTNode *c = node->cases; c; c = c->next) {
        if (c->is_default) {
            if (first) {
                pad(out, indent);
                fprintf(out, "{\n");
            } else {
                fprintf(out, " else {\n");
            }
            if (c->body) emit_block(out, c->body, table, indent + 1);
            pad(out, indent);
            fprintf(out, "}");
            first = 0;
            break;
        } else {
            pad(out, indent);
            if (first) fprintf(out, "if (");
            else fprintf(out, " else if (");
            /* Use strcmp for string comparison, == for numeric/bool */
            if (node->var_type == TYPE_STRING) {
                fprintf(out, "strcmp(%s, %s) == 0) {\n", node->value, c->value);
            } else {
                fprintf(out, "(%s) == (%s)) {\n", node->value, c->value);
            }
            if (c->body) emit_block(out, c->body, table, indent + 1);
            pad(out, indent);
            fprintf(out, "}");
            first = 0;
        }
    }
    if (!first) fprintf(out, "\n");
}

static void emit_cleanup_unwind(FILE *out, SymbolTable *table, int indent, int target) {
    int saved = g_cleanup_count;
    for (int i = saved - 1; i >= target; i--) {
        CgCleanup *c = &g_cleanups[i];
        pad(out, indent);
        fprintf(out, "_ltng_try_top = %s;\n", c->top_expr);
        if (c->finally_body) {
            g_cleanup_count = i; /* a return/throw in finally must not re-run itself */
            emit_block(out, c->finally_body, table, indent);
            g_cleanup_count = saved;
        }
    }
}

static void codegen_catch_bind(FILE *out, ASTNode *node, int indent) {
    if (!node->name[0]) return;
    const char *cname = node->name;
    ObjSchema *sc = obj_lookup(cname);

    pad(out, indent);
    fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", cname);
    pad(out, indent);
    pad(out, indent);
    fprintf(out, "_ltng_locals_track_slot(&%s);\n", cname);
    fprintf(out, "_ltng_exc_ensure(); _ltng_ds_setfmt(&%s, \"%%s: %%s\", _ltng_exc_s(_ltng_exc_type), _ltng_exc_s(_ltng_exc_msg));\n",
        cname);

    if (!sc) return;
    for (int i = 0; i < sc->count; i++) {
        char *fv = obj_resolve_field_alloc(cname, sc->fields[i].name);
        const char *fname = sc->fields[i].name;
        pad(out, indent);
        fprintf(out, "char *%s = _ltng_ds_new(\"\");\n", fv);
        pad(out, indent);
        pad(out, indent);
        fprintf(out, "_ltng_locals_track_slot(&%s);\n", fv);
        if (strcmp(fname, "type") == 0) {
            fprintf(out, "_ltng_ds_set(&%s, _ltng_exc_type);\n", fv);
        } else if (strcmp(fname, "message") == 0) {
            fprintf(out, "_ltng_ds_set(&%s, _ltng_exc_msg);\n", fv);
        } else if (strcmp(fname, "trace") == 0 || strcmp(fname, "stack") == 0) {
            fprintf(out, "_ltng_ds_set(&%s, _ltng_exc_trace);\n", fv);
        } else if (strcmp(fname, "line") == 0) {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%d\", _ltng_exc_line);\n", fv);
        } else if (strcmp(fname, "column") == 0) {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%d\", _ltng_exc_col);\n", fv);
        } else if (strcmp(fname, "function") == 0) {
            fprintf(out, "_ltng_ds_set(&%s, _ltng_exc_func);\n", fv);
        } else if (strcmp(fname, "value") == 0) {
            fprintf(out, "_ltng_ds_set(&%s, _ltng_exc_value);\n", fv);
        } else if (strcmp(fname, "obj") == 0) {
            fprintf(out, "_ltng_ds_set(&%s, %s);\n", fv, cname);
        } else {
            fprintf(out, "_ltng_ds_set(&%s, _ltng_exc_extra_get(\"%s\"));\n", fv, fname);
        }
        free(fv);
    }
}

static void codegen_try(FILE *out, ASTNode *node, SymbolTable *table, int indent) {
    int id = g_try_uid++;
    char *tf=_ltng_cfmt("_ltng_tf%d", id), *tr=_ltng_cfmt("_ltng_tr%d", id), *cf=_ltng_cfmt("_ltng_cf%d", id), *cr=_ltng_cfmt("_ltng_cr%d", id), *es=_ltng_cfmt("_ltng_es%d", id), *ec=_ltng_cfmt("_ltng_ec%d", id), *ef=_ltng_cfmt("_ltng_ef%d", id), *er=_ltng_cfmt("_ltng_er%d", id), *ee=_ltng_cfmt("_ltng_ee%d", id);
    if(!tf||!tr||!cf||!cr||!es||!ec||!ef||!er||!ee){free(tf);free(tr);free(cf);free(cr);free(es);free(ec);free(ef);free(er);free(ee);return;}
    int base = g_cleanup_count;

    pad(out, indent); fprintf(out, "{\n");
    pad(out, indent + 1); fprintf(out, "LtngTryFrame %s;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.prev = _ltng_try_top;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.stack_depth = _ltng_stack_depth;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.arena_len = _ltng_arena_len;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.arena_fdepth = _ltng_arena_fdepth;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.locals_len = _ltng_locals_len;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.locals_fdepth = _ltng_locals_fdepth;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.cap_len = _ltng_cap_len;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.cap_fdepth = _ltng_cap_fdepth;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.at_len = _ltng_at_len;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.at_fdepth = _ltng_at_fdepth;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.roots_len = _ltng_roots_len;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.roots_fdepth = _ltng_roots_fdepth;\n", tf);
    pad(out, indent + 1); fprintf(out, "%s.exc_save_depth = _ltng_exc_save_rt_len;\n", tf);
    pad(out, indent + 1); fprintf(out, "_ltng_try_top = &%s;\n", tf);
    pad(out, indent + 1); fprintf(out, "int %s = setjmp(%s.env);\n", tr, tf);
    pad(out, indent + 1); fprintf(out, "if (%s == 0) {\n", tr);

    ensure_cleanup_cap();
    if (g_cleanup_count < g_cleanup_cap) {
        CgCleanup *c = &g_cleanups[g_cleanup_count++];
        c->top_expr = _ltng_cfmt("%s.prev", tf);
        c->finally_body = node->has_finally ? node->cases : NULL;
    }

    if (node->body) emit_block(out, node->body, table, indent + 2);

    int has_else = node->has_else && node->else_body;
    int has_finally = node->has_finally && node->cases;

    if (has_else) {
        /* Success path: restore the try frame before running else so that an
           exception from else is not caught by this construct's catch. */
        pad(out, indent + 2); fprintf(out, "_ltng_try_top = %s.prev;\n", tf);
        if (has_finally) {
            /* Guard the else body so a throw still runs finally, then
               propagates to an outer handler. */
            pad(out, indent + 2); fprintf(out, "{\n");
            pad(out, indent + 3); fprintf(out, "LtngTryFrame %s;\n", ef);
            pad(out, indent + 3); fprintf(out, "%s.prev = _ltng_try_top;\n", ef);
            pad(out, indent + 3); fprintf(out, "%s.stack_depth = _ltng_stack_depth;\n", ef);
            pad(out, indent + 3); fprintf(out, "%s.arena_len = _ltng_arena_len;\n", ef);
            pad(out, indent + 3); fprintf(out, "%s.arena_fdepth = _ltng_arena_fdepth;\n", ef);
            pad(out, indent + 3); fprintf(out, "%s.locals_len = _ltng_locals_len;\n", ef);
            pad(out, indent + 3); fprintf(out, "%s.locals_fdepth = _ltng_locals_fdepth;\n", ef);
            pad(out, indent + 3); fprintf(out, "%s.cap_len = _ltng_cap_len;\n", ef);
            pad(out, indent + 3); fprintf(out, "%s.cap_fdepth = _ltng_cap_fdepth;\n", ef);
            pad(out, indent + 3); fprintf(out, "%s.at_len = _ltng_at_len;\n", ef);
            pad(out, indent + 3); fprintf(out, "%s.at_fdepth = _ltng_at_fdepth;\n", ef);
    pad(out, indent + 3); fprintf(out, "%s.roots_len = _ltng_roots_len;\n", ef);
    pad(out, indent + 3); fprintf(out, "%s.roots_fdepth = _ltng_roots_fdepth;\n", ef);
            pad(out, indent + 3); fprintf(out, "%s.exc_save_depth = _ltng_exc_save_rt_len;\n", ef);
            pad(out, indent + 3); fprintf(out, "_ltng_try_top = &%s;\n", ef);
            pad(out, indent + 3); fprintf(out, "int %s = setjmp(%s.env);\n", er, ef);
            pad(out, indent + 3); fprintf(out, "if (%s == 0) {\n", er);
            emit_block(out, node->else_body, table, indent + 4);
            pad(out, indent + 4); fprintf(out, "_ltng_try_top = %s.prev;\n", ef);
            if (g_cleanup_count > base) g_cleanup_count--;
            {
                int saved = g_cleanup_count;
                g_cleanup_count = base;
                emit_block(out, node->cases, table, indent + 4);
                g_cleanup_count = saved;
            }
            pad(out, indent + 3); fprintf(out, "} else {\n");
            pad(out, indent + 4); fprintf(out, "_ltng_try_top = %s.prev;\n", ef);
            pad(out, indent + 4); fprintf(out, "_ltng_stack_depth = %s.stack_depth;\n", ef);
            pad(out, indent + 4); fprintf(out, "_ltng_arena_restore(%s.arena_len, %s.arena_fdepth);\n", ef, ef);
            pad(out, indent + 4); fprintf(out, "_ltng_locals_restore(%s.locals_len, %s.locals_fdepth);\n", ef, ef); pad(out, indent + 4); fprintf(out, "_ltng_cap_restore(%s.cap_len, %s.cap_fdepth);\n", ef, ef);
            pad(out, indent + 4); fprintf(out, "_ltng_at_restore(%s.at_len, %s.at_fdepth);\n", ef, ef);
    pad(out, indent + 4); fprintf(out, "_ltng_roots_restore(%s.roots_len, %s.roots_fdepth);\n", ef, ef);
            if (g_cleanup_count > base) g_cleanup_count--;
            pad(out, indent + 4); fprintf(out, "LtngExcSaved %s; _ltng_exc_saved_init(&%s);\n", ee, ee);
            pad(out, indent + 4); fprintf(out, "_ltng_exc_save_to(&%s);\n", ee);
            pad(out, indent + 4); fprintf(out, "_ltng_exc_save_rt_push(&%s);\n", ee);
            _exc_save_push(ee);
            {
                int saved = g_cleanup_count;
                g_cleanup_count = base;
                emit_block(out, node->cases, table, indent + 4);
                g_cleanup_count = saved;
            }
            _exc_save_pop();
            pad(out, indent + 4); fprintf(out, "_ltng_exc_save_rt_pop(&%s);\n", ee);
            pad(out, indent + 4); fprintf(out, "_ltng_exc_restore_from(&%s); _ltng_exc_saved_free(&%s);\n", ee, ee);
            pad(out, indent + 4); fprintf(out, "_ltng_rethrow();\n");
            pad(out, indent + 3); fprintf(out, "}\n");
            pad(out, indent + 2); fprintf(out, "}\n");
        } else {
            if (g_cleanup_count > base) g_cleanup_count--;
            emit_block(out, node->else_body, table, indent + 2);
        }
    } else {
        if (g_cleanup_count > base) g_cleanup_count--;
        pad(out, indent + 2); fprintf(out, "_ltng_try_top = %s.prev;\n", tf);
        if (has_finally) {
            int saved = g_cleanup_count;
            g_cleanup_count = base;
            emit_block(out, node->cases, table, indent + 2);
            g_cleanup_count = saved;
        }
    }

    pad(out, indent + 1); fprintf(out, "} else {\n");
    pad(out, indent + 2); fprintf(out, "_ltng_try_top = %s.prev;\n", tf);
    pad(out, indent + 2); fprintf(out, "_ltng_stack_depth = %s.stack_depth;\n", tf);
    pad(out, indent + 2); fprintf(out, "_ltng_arena_restore(%s.arena_len, %s.arena_fdepth);\n", tf, tf);
    pad(out, indent + 2); fprintf(out, "_ltng_locals_restore(%s.locals_len, %s.locals_fdepth);\n", tf, tf); pad(out, indent + 2); fprintf(out, "_ltng_cap_restore(%s.cap_len, %s.cap_fdepth);\n", tf, tf);
    pad(out, indent + 2); fprintf(out, "_ltng_at_restore(%s.at_len, %s.at_fdepth);\n", tf, tf);
    pad(out, indent + 2); fprintf(out, "_ltng_roots_restore(%s.roots_len, %s.roots_fdepth);\n", tf, tf);

    if (node->has_catch) {
        ASTNode *cc_first = node->params;
        int old_style = (!cc_first && node->orelse);
        int cc_n = 0;
        for (ASTNode *c = cc_first; c; c = c->next) cc_n++;
        if (old_style) cc_n = 1;

        for (int ci = 0; ci < cc_n; ci++) {
            ASTNode *cc = NULL;
            if (!old_style) { cc = cc_first; for (int k=0;k<ci;k++) cc = cc->next; }
            const char *ct = old_style ? node->catch_type : (cc ? cc->catch_type : NULL);
            int has_type = (ct && ct[0]);
            ASTNode *cbody = old_style ? node->orelse : (cc ? cc->body : NULL);
            ASTNode *cbind = old_style ? node : cc;

            if (has_type) {
                pad(out, indent + 2); fprintf(out, "if (");
                {
                    const char *p = ct;
                    int first_t = 1;
                    while (*p) {
                        const char *bar = strchr(p, '|');
                        int len = bar ? (int)(bar - p) : (int)strlen(p);
                        if (!first_t) fprintf(out, " || ");
                        fprintf(out, "_ltng_exc_type_is_a(_ltng_exc_s(_ltng_exc_type), \"%.*s\")", len, p);
                        first_t = 0;
                        if (!bar) break;
                        p = bar + 1;
                    }
                }
                fprintf(out, ") {\n");
            } else {
                pad(out, indent + 2); fprintf(out, "{\n");
            }
            int bi = indent + 3;

            if (node->has_finally) {
                pad(out, bi); fprintf(out, "int _rsl%d_%d=_ltng_roots_len; int _rsf%d_%d=_ltng_roots_fdepth;\n", id, ci, id, ci);
                codegen_catch_bind(out, cbind, bi);
                char *cfv=_ltng_cfmt("_ltng_cf%d_%d", id, ci);
                char *crv=_ltng_cfmt("_ltng_cr%d_%d", id, ci);
                char *ecv=_ltng_cfmt("_ltng_ec%d_%d", id, ci);
                if(cfv&&crv&&ecv) {
                    pad(out, bi); fprintf(out, "LtngTryFrame %s;\n", cfv);
                    pad(out, bi); fprintf(out, "%s.prev = _ltng_try_top;\n", cfv);
                    pad(out, bi); fprintf(out, "%s.stack_depth = _ltng_stack_depth;\n", cfv);
                    pad(out, bi); fprintf(out, "%s.arena_len = _ltng_arena_len;\n", cfv);
                    pad(out, bi); fprintf(out, "%s.arena_fdepth = _ltng_arena_fdepth;\n", cfv);
                    pad(out, bi); fprintf(out, "%s.locals_len = _ltng_locals_len;\n", cfv);
                    pad(out, bi); fprintf(out, "%s.locals_fdepth = _ltng_locals_fdepth;\n", cfv);
                    pad(out, bi); fprintf(out, "%s.cap_len = _ltng_cap_len;\n", cfv);
                    pad(out, bi); fprintf(out, "%s.cap_fdepth = _ltng_cap_fdepth;\n", cfv);
                    pad(out, bi); fprintf(out, "%s.at_len = _ltng_at_len;\n", cfv);
                    pad(out, bi); fprintf(out, "%s.at_fdepth = _ltng_at_fdepth;\n", cfv);
    pad(out, bi); fprintf(out, "%s.roots_len = _ltng_roots_len;\n", cfv);
    pad(out, bi); fprintf(out, "%s.roots_fdepth = _ltng_roots_fdepth;\n", cfv);
                    pad(out, bi); fprintf(out, "%s.exc_save_depth = _ltng_exc_save_rt_len;\n", cfv);
                    pad(out, bi); fprintf(out, "_ltng_try_top = &%s;\n", cfv);
                    pad(out, bi); fprintf(out, "int %s = setjmp(%s.env);\n", crv, cfv);
                    pad(out, bi); fprintf(out, "if (%s == 0) {\n", crv);

                    ensure_cleanup_cap();
                    if (g_cleanup_count < g_cleanup_cap) {
                        CgCleanup *cl = &g_cleanups[g_cleanup_count++];
                        cl->top_expr = _ltng_cfmt("%s.prev", cfv);
                        cl->finally_body = node->cases;
                    }
                    if (cbody) emit_block(out, cbody, table, bi + 1);
                    if (g_cleanup_count > base) g_cleanup_count--;
                    pad(out, bi + 1); fprintf(out, "_ltng_try_top = %s.prev;\n", cfv);
                    {
                        int saved = g_cleanup_count;
                        g_cleanup_count = base;
                        if (node->cases) emit_block(out, node->cases, table, bi + 1);
                        g_cleanup_count = saved;
                    }
                    pad(out, bi); fprintf(out, "} else {\n");
                    pad(out, bi + 1); fprintf(out, "_ltng_try_top = %s.prev;\n", cfv);
                    pad(out, bi + 1); fprintf(out, "_ltng_stack_depth = %s.stack_depth;\n", cfv);
                    pad(out, bi + 1); fprintf(out, "_ltng_arena_restore(%s.arena_len, %s.arena_fdepth);\n", cfv, cfv);
                    pad(out, bi + 1); fprintf(out, "_ltng_locals_restore(%s.locals_len, %s.locals_fdepth);\n", cfv, cfv); pad(out, bi + 1); fprintf(out, "_ltng_cap_restore(%s.cap_len, %s.cap_fdepth);\n", cfv, cfv);
                    pad(out, bi + 1); fprintf(out, "_ltng_at_restore(%s.at_len, %s.at_fdepth);\n", cfv, cfv);
    pad(out, bi + 1); fprintf(out, "_ltng_roots_restore(%s.roots_len, %s.roots_fdepth);\n", cfv, cfv);
                    pad(out, bi + 1); fprintf(out, "LtngExcSaved %s; _ltng_exc_saved_init(&%s);\n", ecv, ecv);
                    pad(out, bi + 1); fprintf(out, "_ltng_exc_save_to(&%s);\n", ecv);
                    pad(out, bi + 1); fprintf(out, "_ltng_exc_save_rt_push(&%s);\n", ecv);
                    _exc_save_push(ecv);
                    {
                        int saved = g_cleanup_count;
                        g_cleanup_count = base;
                        if (node->cases) emit_block(out, node->cases, table, bi + 1);
                        g_cleanup_count = saved;
                    }
                    _exc_save_pop();
                    pad(out, bi + 1); fprintf(out, "_ltng_exc_save_rt_pop(&%s);\n", ecv);
                    pad(out, bi + 1); fprintf(out, "_ltng_exc_restore_from(&%s); _ltng_exc_saved_free(&%s);\n", ecv, ecv);
                    pad(out, bi + 1); fprintf(out, "_ltng_rethrow();\n");
                    pad(out, bi); fprintf(out, "}\n");
                }
                free(cfv);free(crv);free(ecv);
            } else {
                pad(out, bi); fprintf(out, "int _rsl%d_%d=_ltng_roots_len; int _rsf%d_%d=_ltng_roots_fdepth;\n", id, ci, id, ci);
                codegen_catch_bind(out, cbind, bi);
                if (cbody) emit_block(out, cbody, table, bi);
            }

            pad(out, bi); fprintf(out, "_ltng_roots_restore(_rsl%d_%d, _rsf%d_%d);\n", id, ci, id, ci);
            pad(out, bi); fprintf(out, "goto _ltng_cd%d;\n", id);
            pad(out, indent + 2); fprintf(out, "}\n");
        }

        /* No catch matched: run finally (if any) and rethrow */
        if (node->has_finally) {
            pad(out, indent + 2); fprintf(out, "LtngExcSaved _ltng_cm%d; _ltng_exc_saved_init(&_ltng_cm%d);\n", id, id);
            pad(out, indent + 2); fprintf(out, "_ltng_exc_save_to(&_ltng_cm%d);\n", id);
            pad(out, indent + 2); fprintf(out, "_ltng_exc_save_rt_push(&_ltng_cm%d);\n", id);
            { char *_cmn = _ltng_cfmt("_ltng_cm%d", id); if (_cmn) { _exc_save_push(_cmn); free(_cmn); } }
            {
                int saved = g_cleanup_count;
                g_cleanup_count = base;
                if (node->cases) emit_block(out, node->cases, table, indent + 2);
                g_cleanup_count = saved;
            }
            _exc_save_pop();
            pad(out, indent + 2); fprintf(out, "_ltng_exc_save_rt_pop(&_ltng_cm%d);\n", id);
            pad(out, indent + 2); fprintf(out, "_ltng_exc_restore_from(&_ltng_cm%d); _ltng_exc_saved_free(&_ltng_cm%d);\n", id, id);
        }
        pad(out, indent + 2); fprintf(out, "_ltng_rethrow();\n");
        pad(out, indent + 2); fprintf(out, "_ltng_cd%d: ;\n", id);
    } else {
        pad(out, indent + 2); fprintf(out, "LtngExcSaved %s; _ltng_exc_saved_init(&%s);\n", es, es);
        pad(out, indent + 2); fprintf(out, "_ltng_exc_save_to(&%s);\n", es);
        pad(out, indent + 2); fprintf(out, "_ltng_exc_save_rt_push(&%s);\n", es);
        _exc_save_push(es);
        {
            int saved = g_cleanup_count;
            g_cleanup_count = base;
            if (node->cases) emit_block(out, node->cases, table, indent + 2);
            g_cleanup_count = saved;
        }
        _exc_save_pop();
        pad(out, indent + 2); fprintf(out, "_ltng_exc_save_rt_pop(&%s);\n", es);
        pad(out, indent + 2); fprintf(out, "_ltng_exc_restore_from(&%s); _ltng_exc_saved_free(&%s);\n", es, es);
        pad(out, indent + 2); fprintf(out, "_ltng_rethrow();\n");
    }

    pad(out, indent + 1); fprintf(out, "}\n");
    pad(out, indent); fprintf(out, "}\n");
    free(tf);free(tr);free(cf);free(cr);free(es);free(ec);free(ef);free(er);free(ee);
}

static int __attribute__((unused)) _expr_is_call_buf(const char *v) {
    return v && (strstr(v, "_ltng_retbuf") || strstr(v, "__ltng_call_indirect"));
}

static void emit_return_value(FILE *out, ASTNode *node, const char *target, int indent) {
    if (g_codegen_current_fn && g_codegen_current_fn->return_type == TYPE_ARRAY) {
        if (node->value[0] == '\0' && node->is_expr == 0) {
            pad(out, indent); fprintf(out, "%s = _ltng_ah_new_copy(NULL, 0, 0);\n", target);
            return;
        }
        pad(out, indent);
        fprintf(out, "%s = _ltng_ah_unbox(%s);\n", target, node->value[0] ? node->value : "\"\"");
        return;
    }
    if (node->value[0] == '\0' && node->is_expr == 0) {
        pad(out, indent); fprintf(out, "%s[0] = '\\0';\n", target);
        return;
    }
    /* Enforce annotated function return type coercion (int/float) for distinct semantics. */
    if (g_codegen_current_fn && g_codegen_current_fn->has_return_type) {
        VarType want = g_codegen_current_fn->return_type;
        int bare_call = (node->fs_sc == 1);
        if (want == TYPE_INT) {
            pad(out, indent);
            if (bare_call || node->is_variable || node->var_type == TYPE_STRING || node->var_type == TYPE_CHAR ||
                node->var_type == TYPE_OBJECT || node->var_type == TYPE_NULL ||
                strstr(node->value, "_ltng_add_sn") == node->value) {
                fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)atoll(%s));\n",
                    target, node->value[0] ? node->value : "\"0\"");
            } else if ((node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM)) {
                fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)(double)(%s));\n",
                    target, node->value[0] ? node->value : "0");
            } else if (node->var_type == TYPE_BOOL) {
                fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)((%s)?1:0));\n",
                    target, node->value[0] ? node->value : "0");
            } else {
                fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)(%s));\n",
                    target, node->value[0] ? node->value : "0");
            }
            return;
        } else if ((want == TYPE_FLOAT || want == TYPE_NUM)) {
            pad(out, indent);
            if (bare_call || node->is_variable || node->var_type == TYPE_STRING || node->var_type == TYPE_CHAR ||
                node->var_type == TYPE_OBJECT || node->var_type == TYPE_NULL ||
                strstr(node->value, "_ltng_add_sn") == node->value) {
                fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)atof(%s));\n",
                    target, node->value[0] ? node->value : "\"0\"");
            } else {
                fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n",
                    target, node->value[0] ? node->value : "0");
            }
            return;
        }
    }
    int bare_call = (node->fs_sc == 1);
    if (node->var_type == TYPE_STRING || node->var_type == TYPE_CHAR || node->var_type == TYPE_OBJECT || node->var_type == TYPE_NULL ||
        node->var_type == TYPE_ARRAY || node->var_type == TYPE_NULL ||
        strstr(node->value, "_ltng_add_sn") == node->value) {
        if (!node->is_expr && !node->is_variable && node->value[0] != '\0' && has_interpolation(node->value)) {
            codegen_assign_interpolated(out, target, node->value, indent);
        } else {
            pad(out, indent);
            fprintf(out, "_ltng_ds_set(&%s, %s);\n",
                target, node->value[0] ? node->value : "\"\"");
        }
    } else if ((node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM)) {
        pad(out, indent);
        if (bare_call) {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)atof(%s));\n",
                target, node->value[0] ? node->value : "\"0\"");
        } else {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n",
                target, node->value[0] ? node->value : "0");
        }
    } else if (node->var_type == TYPE_BOOL) {
        pad(out, indent);
        fprintf(out, "_ltng_ds_set(&%s, (%s) ? \"true\" : \"false\");\n",
            target, node->value[0] ? node->value : "0");
    } else {
        pad(out, indent);
        /* Function calls return string buffers (char*); parse when typed as numeric. */
        if (bare_call) {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)atoll(%s));\n",
                target, node->value[0] ? node->value : "\"0\"");
        } else if (strchr(node->value, '.')) {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%g\", (double)(%s));\n",
                target, node->value[0] ? node->value : "0");
        } else {
            fprintf(out, "_ltng_ds_setfmt(&%s, \"%%lld\", (long long)(%s));\n",
                target, node->value[0] ? node->value : "0");
        }
    }
}

static void codegen_statement(FILE *out, ASTNode *node, SymbolTable *table, int indent) {
    if (!node) return;
    pad(out, indent); fprintf(out, "_ltng_arena_reset();\n");
    pad(out, indent); fprintf(out, "_ltng_gc_collect();\n");
    switch (node->type) {
        case NODE_LET:
        case NODE_CONST:
            codegen_assign(out, node, indent);
            break;
        case NODE_SET:
            codegen_set(out, node, indent);
            break;
        case NODE_WRITE:
        case NODE_WARN:
            codegen_write(out, node, table, indent);
            break;
        case NODE_ARRAY_PUSH: {
            char *arrname = _ltng_cfmt("%s__ah->d", node->name ? node->name : "");
            pad(out, indent);
            {
                ObjSchema *_osc = NULL;
                if (node->value && node->value[0]) _osc = obj_lookup(node->value);
                if (_osc && (node->var_type == TYPE_OBJECT || node->var_type == TYPE_STRING)) {
                    fprintf(out, "{ _ltng_objh *__oh = _ltng_objh_new(%d); ", _osc->count);
                    for (int _oi = 0; _oi < _osc->count; _oi++) {
                        char *_fv = obj_resolve_field_alloc(node->value, _osc->fields[_oi].name);
                        fprintf(out, "_ltng_objh_set(__oh, \"%s\", %s ? %s : \"\"); ", _osc->fields[_oi].name, _fv, _fv);
                        free(_fv);
                    }
                    fprintf(out, "char *__apv = _ltng_objh_box(__oh); _ltng_arr_push(&%s, &%s__ah->len, &%s__ah->cap, __apv); }\n",
                        arrname, node->name, node->name);
                } else if (node->var_type == TYPE_BOOL) {
                fprintf(out, "_ltng_arr_pushv(&%s, &%s__ah->len, &%s__ah->cap, _ltng_v_bool((%s) ? 1 : 0));\n",
                    arrname, node->name, node->name, node->value);
            } else if (node->var_type == TYPE_INT) {
                fprintf(out, "_ltng_arr_pushv(&%s, &%s__ah->len, &%s__ah->cap, _ltng_v_int((long long)(%s)));\n",
                    arrname, node->name, node->name, node->value);
            } else if (node->var_type == TYPE_FLOAT) {
                fprintf(out, "_ltng_arr_pushv(&%s, &%s__ah->len, &%s__ah->cap, _ltng_v_float((double)(%s)));\n",
                    arrname, node->name, node->name, node->value);
            } else if (node->var_type == TYPE_NUM) {
                fprintf(out, "_ltng_arr_pushv(&%s, &%s__ah->len, &%s__ah->cap, _ltng_v_num((double)(%s)));\n",
                    arrname, node->name, node->name, node->value);
            } else {
                fprintf(out, "_ltng_arr_pushv(&%s, &%s__ah->len, &%s__ah->cap, _ltng_v_from_cstr_dyn((%s)?(%s):\"\"));\n",
                    arrname, node->name, node->name, node->value, node->value);
            }
            }
            free(arrname);
            break;
        }
        case NODE_ARRAY_POP: {
            char *arrname = _ltng_cfmt("%s__ah->d", node->name ? node->name : "");
            pad(out, indent);
            if (node->value[0] == '\0') {
                /* pop() - no args, discard result */
                fprintf(out, "_ltng_arr_pop(%s, &%s__ah->len);\n", arrname, node->name);
            } else {
                /* pop(index) - discard result */
                fprintf(out, "{ int __pi = (int)(%s); _ltng_arr_pop_index(%s, &%s__ah->len, __pi); }\n",
                    node->value, arrname, node->name);
            }
            free(arrname);
            break;
        }
        case NODE_ARRAY_SET: {
            char *arrname = _ltng_cfmt("%s__ah->d", node->name ? node->name : "");
            pad(out, indent);
            if (node->is_expr) {
                if (node->var_type == TYPE_INT) {
                    fprintf(out, "{ int __aidx = %s; _ltng_arr_setv(%s, &%s__ah->len, &%s__ah->cap, __aidx, _ltng_v_int((long long)(%s))); }\n",
                        node->array_index, arrname, node->name, node->name, node->value);
                } else if (node->var_type == TYPE_FLOAT) {
                    fprintf(out, "{ int __aidx = %s; _ltng_arr_setv(%s, &%s__ah->len, &%s__ah->cap, __aidx, _ltng_v_float((double)(%s))); }\n",
                        node->array_index, arrname, node->name, node->name, node->value);
                } else if (node->var_type == TYPE_NUM) {
                    fprintf(out, "{ int __aidx = %s; _ltng_arr_setv(%s, &%s__ah->len, &%s__ah->cap, __aidx, _ltng_v_num((double)(%s))); }\n",
                        node->array_index, arrname, node->name, node->name, node->value);
                } else if (node->var_type == TYPE_BOOL) {
                    fprintf(out, "{ int __aidx = %s; _ltng_arr_setv(%s, &%s__ah->len, &%s__ah->cap, __aidx, _ltng_v_bool((%s) ? 1 : 0)); }\n",
                        node->array_index, arrname, node->name, node->name, node->value);
                } else {
                    ObjSchema *_osc = (node->value && node->value[0]) ? obj_lookup(node->value) : NULL;
                    if (_osc && (node->var_type == TYPE_OBJECT || node->var_type == TYPE_STRING)) {
                        fprintf(out, "{ int __aidx = %s; _ltng_objh *__oh = _ltng_objh_new(%d); ", node->array_index, _osc->count);
                        for (int _oi = 0; _oi < _osc->count; _oi++) {
                            char *_fv = obj_resolve_field_alloc(node->value, _osc->fields[_oi].name);
                            fprintf(out, "_ltng_objh_set(__oh, \"%s\", %s ? %s : \"\"); ", _osc->fields[_oi].name, _fv, _fv);
                            free(_fv);
                        }
                        fprintf(out, "char *__apv = _ltng_objh_box(__oh); _ltng_arr_set(%s, &%s__ah->len, &%s__ah->cap, __aidx, __apv); }\n",
                            arrname, node->name, node->name);
                    } else {
                        fprintf(out, "{ int __aidx = %s; _ltng_arr_set(%s, &%s__ah->len, &%s__ah->cap, __aidx, %s); }\n",
                            node->array_index, arrname, node->name, node->name, node->value);
                    }
                }
            } else {
                fprintf(out, "{ int __aidx = %s; _ltng_arr_set(%s, &%s__ah->len, &%s__ah->cap, __aidx, \"%s\"); }\n",
                    node->array_index, arrname, node->name, node->name, node->value);
            }
            free(arrname);
            break;
        }
        case NODE_ARRAY_FIELD_SET: {
            char *arrname = _ltng_cfmt("%s__ah->d", node->name ? node->name : "");
            pad(out, indent);
            const char *_rhs = node->for_start ? node->for_start : "\"\"";
            if (node->var_type == TYPE_INT) {
                fprintf(out, "{ int __aidx = %s; const char *__ae = _ltng_arr_get(%s, %s__ah->len, __aidx); _ltng_objh *__oh = _ltng_objh_unbox(__ae); if (__oh) { _ltng_objh_setv(__oh, \"%s\", _ltng_v_int((long long)(%s))); } }\n",
                    node->array_index, arrname, node->name, node->value, _rhs);
            } else if (node->var_type == TYPE_FLOAT) {
                fprintf(out, "{ int __aidx = %s; const char *__ae = _ltng_arr_get(%s, %s__ah->len, __aidx); _ltng_objh *__oh = _ltng_objh_unbox(__ae); if (__oh) { _ltng_objh_setv(__oh, \"%s\", _ltng_v_float((double)(%s))); } }\n",
                    node->array_index, arrname, node->name, node->value, _rhs);
            } else if (node->var_type == TYPE_NUM) {
                fprintf(out, "{ int __aidx = %s; const char *__ae = _ltng_arr_get(%s, %s__ah->len, __aidx); _ltng_objh *__oh = _ltng_objh_unbox(__ae); if (__oh) { _ltng_objh_setv(__oh, \"%s\", _ltng_v_num((double)(%s))); } }\n",
                    node->array_index, arrname, node->name, node->value, _rhs);
            } else if (node->var_type == TYPE_BOOL) {
                fprintf(out, "{ int __aidx = %s; const char *__ae = _ltng_arr_get(%s, %s__ah->len, __aidx); _ltng_objh *__oh = _ltng_objh_unbox(__ae); if (__oh) { _ltng_objh_setv(__oh, \"%s\", _ltng_v_bool((%s) ? 1 : 0)); } }\n",
                    node->array_index, arrname, node->name, node->value, _rhs);
            } else {
                fprintf(out, "{ int __aidx = %s; const char *__ae = _ltng_arr_get(%s, %s__ah->len, __aidx); _ltng_objh *__oh = _ltng_objh_unbox(__ae); if (__oh) { _ltng_objh_set(__oh, \"%s\", %s); } }\n",
                    node->array_index, arrname, node->name, node->value, _rhs);
            }
            free(arrname);
            break;
        }
        case NODE_ARRAY_INSERT: {
            char *arrname = _ltng_cfmt("%s__ah->d", node->name ? node->name : "");
            /* arr.insert(i, x) statement: node->name = arr cname,
               node->value = index expr, node->array_index = element expr. */
            pad(out, indent);
            if (node->var_type == TYPE_INT) {
                fprintf(out, "{ int __ii = (int)(%s); _ltng_arr_insertv(&%s, &%s__ah->len, &%s__ah->cap, __ii, _ltng_v_int((long long)(%s))); }\n",
                    node->value, arrname, node->name, node->name, node->array_index);
            } else if (node->var_type == TYPE_FLOAT) {
                fprintf(out, "{ int __ii = (int)(%s); _ltng_arr_insertv(&%s, &%s__ah->len, &%s__ah->cap, __ii, _ltng_v_float((double)(%s))); }\n",
                    node->value, arrname, node->name, node->name, node->array_index);
            } else if (node->var_type == TYPE_NUM) {
                fprintf(out, "{ int __ii = (int)(%s); _ltng_arr_insertv(&%s, &%s__ah->len, &%s__ah->cap, __ii, _ltng_v_num((double)(%s))); }\n",
                    node->value, arrname, node->name, node->name, node->array_index);
            } else if (node->var_type == TYPE_BOOL) {
                fprintf(out, "{ int __ii = (int)(%s); _ltng_arr_insertv(&%s, &%s__ah->len, &%s__ah->cap, __ii, _ltng_v_bool((%s) ? 1 : 0)); }\n",
                    node->value, arrname, node->name, node->name, node->array_index);
            } else {
                fprintf(out, "{ int __ii = (int)(%s); _ltng_arr_insertv(&%s, &%s__ah->len, &%s__ah->cap, __ii, _ltng_v_from_cstr_dyn((%s)?(%s):\"\")); }\n",
                    node->value, arrname, node->name, node->name, node->array_index, node->array_index);
            }
            free(arrname);
            break;
        }
        case NODE_ARRAY_REMOVE: {
            char *arrname = _ltng_cfmt("%s__ah->d", node->name ? node->name : "");
            /* arr.remove(i): node->name = arr cname, node->value = index expr. */
            pad(out, indent);
            fprintf(out, "_ltng_arr_remove(%s, &%s__ah->len, (int)(%s));\n",
                arrname, node->name, node->value);
            free(arrname);
            break;
        }
        case NODE_ARRAY_COPY: {
            /* let b = a: alias (is_alias) or a.copy(): deep copy. */
            if (node->is_alias) {
                if (node->array_elem_count == -1) {
                    pad(out, indent); fprintf(out, "_ltng_ah *%s__ah = %s__ah;\n", node->name, node->value);
                    pad(out, indent); fprintf(out, "if (%s__ah) _ltng_ah_retain(%s__ah);\n", node->name, node->name);
                    pad(out, indent); fprintf(out, "_ltng_at_track(&%s__ah);\n", node->name);
                } else {
                    pad(out, indent); fprintf(out, "{ _ltng_ah *__old = %s__ah; if (__old != %s__ah) { %s__ah = %s__ah; if (%s__ah) _ltng_ah_retain(%s__ah); if (__old) _ltng_ah_release(__old); } }\n",
                        node->name, node->value, node->name, node->value, node->name, node->name);
                }
            } else {
                if (node->array_elem_count == -1) {
                    pad(out, indent); fprintf(out, "_ltng_ah *%s__ah = %s__ah ? _ltng_ah_new_copy(%s__ah->d,%s__ah->len,%s__ah->cap) : _ltng_ah_new_copy(NULL,0,0);\n",
                        node->name, node->value, node->value, node->value, node->value);
                    pad(out, indent); fprintf(out, "_ltng_at_track(&%s__ah);\n", node->name);
                } else {
                    pad(out, indent); fprintf(out, "{ _ltng_ah *__s=%s__ah; if(__s) _ltng_arr_copy(__s->d,&%s__ah->d,&%s__ah->len,&%s__ah->cap,__s->len); }\n",
                        node->value, node->name, node->name, node->name);
                }
            }
            break;
        }
        case NODE_ARRAY_SLICE: {
            /* let b = a.slice(s, e): node->name = dst cname, node->value = src cname,
               node->array_index = "start,end" C expressions. */
            if (node->array_elem_count == -1) {
                pad(out, indent); fprintf(out, "_ltng_ah *%s__ah = _ltng_ah_new_copy(NULL,0,0);\n", node->name);
                pad(out, indent); fprintf(out, "_ltng_at_track(&%s__ah);\n", node->name);
            }
            pad(out, indent);
            fprintf(out, "_ltng_arr_slice(%s__ah->d, %s__ah->len, %s, &%s__ah->d, &%s__ah->len, &%s__ah->cap);\n",
                node->value, node->value, node->array_index, node->name, node->name, node->name);
            break;
        }
        case NODE_ARRAY_SORT: {
            /* arr.sort() statement */
            char *arrname = _ltng_cfmt("%s__ah->d", node->name ? node->name : "");
            pad(out, indent);
            fprintf(out, "_ltng_arr_sort(%s, %s__ah->len);\n", arrname, node->name);
            free(arrname);
            break;
        }
        case NODE_ARRAY_REVERSE: {
            /* arr.reverse() statement */
            char *arrname = _ltng_cfmt("%s__ah->d", node->name ? node->name : "");
            pad(out, indent);
            fprintf(out, "_ltng_arr_reverse(%s, %s__ah->len);\n", arrname, node->name);
            free(arrname);
            break;
        }
        case NODE_BLOCK:
            pad(out, indent);
            fprintf(out, "{\n");
            if (node->body) emit_block(out, node->body, table, indent + 1);
            pad(out, indent);
            fprintf(out, "}\n");
            break;
        case NODE_READ:
            codegen_read(out, node, indent);
            break;
        case NODE_UNSET:
            {
                pad(out, indent);
                if (node->var_type == TYPE_STRING || node->var_type == TYPE_CHAR) {
                    fprintf(out, "{ if (%s) _ltng_ds_set(&%s, \"\"); }\n", node->name, node->name);
                } else if (node->var_type == TYPE_ARRAY) {
                    fprintf(out, "{ if (%s__ah) { _ltng_arr_free(%s__ah->d, %s__ah->len); %s__ah->d=NULL; %s__ah->len=0; %s__ah->cap=0; } }\n",
                        node->name, node->name, node->name, node->name, node->name, node->name);
                } else if (node->var_type == TYPE_OBJECT) {
                    fprintf(out, "{ _ltng_ds_set(&%s, \"\"); }\n", node->name);
                } else if (node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM) {
                    fprintf(out, "{ _ltng_ds_set(&%s, \"0\"); }\n", node->name);
                } else if (node->var_type == TYPE_BOOL) {
                    fprintf(out, "{ _ltng_ds_set(&%s, \"false\"); }\n", node->name);
                } else {
                    fprintf(out, "{ _ltng_ds_set(&%s, \"0\"); }\n", node->name);
                }
            }
            break;
        case NODE_IF:
            codegen_if(out, node, table, indent, 1);
            break;
        case NODE_WHILE:
            codegen_while(out, node, table, indent);
            break;
        case NODE_DO_WHILE:
            codegen_do_while(out, node, table, indent);
            break;
        case NODE_FOR:
            codegen_for(out, node, table, indent);
            break;
        case NODE_SWITCH:
            codegen_switch(out, node, table, indent);
            break;
        case NODE_BREAK: {
            int base = (g_loop_depth > 0) ? g_loop_bases[g_loop_depth - 1] : 0;
            if (g_cleanup_count > base) {
                pad(out, indent); fprintf(out, "{\n");
                emit_cleanup_unwind(out, table, indent + 1, base);
                emit_exc_save_free_all(out, indent + 1);
                pad(out, indent + 1); fprintf(out, "break;\n");
                pad(out, indent); fprintf(out, "}\n");
            } else {
                emit_exc_save_free_all(out, indent);
                pad(out, indent); fprintf(out, "break;\n");
            }
            break;
        }
        case NODE_CONTINUE: {
            int base = (g_loop_depth > 0) ? g_loop_bases[g_loop_depth - 1] : 0;
            if (g_cleanup_count > base) {
                pad(out, indent); fprintf(out, "{\n");
                emit_cleanup_unwind(out, table, indent + 1, base);
                emit_exc_save_free_all(out, indent + 1);
                pad(out, indent + 1); fprintf(out, "continue;\n");
                pad(out, indent); fprintf(out, "}\n");
            } else {
                emit_exc_save_free_all(out, indent);
                pad(out, indent); fprintf(out, "continue;\n");
            }
            break;
        }
        case NODE_RETURN: {
            int _ret_arr = (g_codegen_current_fn && g_codegen_current_fn->return_type == TYPE_ARRAY);
            if (g_cleanup_count > 0) {
                pad(out, indent); fprintf(out, "{\n");
                if (_ret_arr) {
                    pad(out, indent + 1), fprintf(out, "_ltng_ah *_ltng_rv = NULL;\n");
                    pad(out, indent + 1), fprintf(out, "_ltng_roots_track((void**)&_ltng_rv, 2);\n");
                } else {
                    pad(out, indent + 1), fprintf(out, "char *_ltng_rv = _ltng_ds_new(\"\");\n");
                    pad(out, indent + 1), fprintf(out, "_ltng_locals_track_slot(&_ltng_rv);\n");
                }
                emit_return_value(out, node, "_ltng_rv", indent + 1);
                emit_cleanup_unwind(out, table, indent + 1, 0);
                if (g_codegen_in_function) {
                    for (int _ld=0; _ld<g_loop_depth; _ld++) { pad(out, indent + 1); fprintf(out, "_ltng_at_pop_frame(); _ltng_roots_pop_frame();\n"); }
                    pad(out, indent + 1); fprintf(out, "_ltng_fn_pop();\n");
                }
                if (g_codegen_in_function && _ret_arr) { pad(out, indent + 1); fprintf(out, "if (_ltng_rv) _ltng_ah_retain(_ltng_rv);\n"); }
                pad(out, indent + 1); fprintf(out, "_ltng_arena_pop_frame();\n");
                if (g_codegen_in_function) {
                    if (_ret_arr) {
                        pad(out, indent + 1); fprintf(out, "_ltng_locals_pop_frame();\n");
                        pad(out, indent + 1); fprintf(out, "_ltng_cap_pop_frame();\n");
                        pad(out, indent + 1); fprintf(out, "_ltng_at_pop_frame();\n");
                        pad(out, indent + 1); fprintf(out, "_ltng_roots_pop_frame();\n");
                        pad(out, indent + 1); fprintf(out, "_ltng_retval = _ltng_rv; return _ltng_v_array(_ltng_retval);\n");
                    } else {
                        pad(out, indent + 1); fprintf(out, "_ltng_locals_untrack(_ltng_rv);\n");
                        pad(out, indent + 1); fprintf(out, "_ltng_ds_set(&_ltng_retval, _ltng_rv); free(_ltng_rv);\n");
                        pad(out, indent + 1); fprintf(out, "_ltng_locals_untrack(_ltng_retval);\n");
                        pad(out, indent + 1); fprintf(out, "_ltng_locals_pop_frame();\n");
                        pad(out, indent + 1); fprintf(out, "_ltng_cap_pop_frame();\n");
                        pad(out, indent + 1); fprintf(out, "_ltng_at_pop_frame();\n");
                        pad(out, indent + 1); fprintf(out, "_ltng_roots_pop_frame();\n");
                        emit_exc_save_free_all(out, indent + 1);
                        { int _rth = g_codegen_current_fn ? (int)g_codegen_current_fn->return_type : 7;
                          if (g_codegen_current_fn && !g_codegen_current_fn->has_return_type && _rth == 3) _rth = 7;
                          pad(out, indent + 1); fprintf(out, "return _ltng_v_box_ret(_ltng_arena_push(_ltng_retval), %d);\n", _rth);
                        }
                    }
                } else {
                    if (!_ret_arr) { pad(out, indent + 1); fprintf(out, "_ltng_locals_untrack(_ltng_rv);\n"); pad(out, indent + 1); fprintf(out, "free(_ltng_rv);\n"); }
                    pad(out, indent + 1); fprintf(out, "_ltng_locals_pop_frame();\n");
                    pad(out, indent + 1); fprintf(out, "_ltng_at_pop_frame();\n");
                    pad(out, indent + 1); fprintf(out, "_ltng_roots_pop_frame();\n");
                    pad(out, indent + 1), fprintf(out, "return _ltng_v_null();\n");
                }
                pad(out, indent); fprintf(out, "}\n");
            } else {
                if (g_codegen_current_fn) emit_obj_return_staging(out, g_codegen_current_fn, node, indent);
                if (g_codegen_in_function) {
                    for (int _ld=0; _ld<g_loop_depth; _ld++) { pad(out, indent); fprintf(out, "_ltng_at_pop_frame(); _ltng_roots_pop_frame();\n"); }
                    emit_return_value(out, node, "_ltng_retval", indent);
                    pad(out, indent); fprintf(out, "_ltng_fn_pop();\n");
                    if (_ret_arr) { pad(out, indent); fprintf(out, "if (_ltng_retval) _ltng_ah_retain(_ltng_retval);\n"); }
                    pad(out, indent); fprintf(out, "_ltng_arena_pop_frame();\n");
                    if (!_ret_arr) { pad(out, indent); fprintf(out, "_ltng_locals_untrack(_ltng_retval);\n"); }
                    pad(out, indent); fprintf(out, "_ltng_locals_pop_frame();\n");
                    pad(out, indent); fprintf(out, "_ltng_cap_pop_frame();\n");
                    pad(out, indent); fprintf(out, "_ltng_at_pop_frame();\n");
                    pad(out, indent); fprintf(out, "_ltng_roots_pop_frame();\n");
                    emit_exc_save_free_all(out, indent);
                    if (_ret_arr)
                        pad(out, indent), fprintf(out, "return _ltng_v_array(_ltng_retval);\n");
                    else
                        { int _rth = g_codegen_current_fn ? (int)g_codegen_current_fn->return_type : 7;
                          if (g_codegen_current_fn && !g_codegen_current_fn->has_return_type && _rth == 3) _rth = 7;
                          pad(out, indent), fprintf(out, "return _ltng_v_box_ret(_ltng_arena_push(_ltng_retval), %d);\n", _rth);
                        }
                } else {
                    pad(out, indent); fprintf(out, "_ltng_fn_pop();\n");
                    pad(out, indent); fprintf(out, "_ltng_arena_pop_frame();\n");
                    pad(out, indent); fprintf(out, "_ltng_locals_pop_frame();\n");
                    pad(out, indent); fprintf(out, "_ltng_at_pop_frame();\n");
                    pad(out, indent); fprintf(out, "_ltng_roots_pop_frame();\n");
                    pad(out, indent); fprintf(out, "return 0;\n");
                }
            }
            break;
        }
        case NODE_TRY:
            codegen_try(out, node, table, indent);
            break;
        case NODE_THROW: {
            if (!node->is_expr) {
                pad(out, indent); fprintf(out, "_ltng_rethrow();\n");
            } else if (node->is_exc_rethrow && node->for_var[0]) {
                const char *ec = node->for_var;
                ObjSchema *_es = obj_lookup(ec);
                int _has_value=0,_has_line=0,_has_col=0,_has_func=0,_has_trace=0;
                if (_es) for (int _i=0;_i<_es->count;_i++) {
                    const char *_fn = _es->fields[_i].name;
                    if (strcmp(_fn,"value")==0) _has_value=1;
                    else if (strcmp(_fn,"line")==0) _has_line=1;
                    else if (strcmp(_fn,"column")==0) _has_col=1;
                    else if (strcmp(_fn,"function")==0) _has_func=1;
                    else if (strcmp(_fn,"trace")==0 || strcmp(_fn,"stack")==0) _has_trace=1;
                }
                char *f_type = obj_resolve_field_alloc(ec, "type");
                char *f_msg = obj_resolve_field_alloc(ec, "message");
                char *f_value = _has_value ? obj_resolve_field_alloc(ec, "value") : NULL;
                char *f_line = _has_line ? obj_resolve_field_alloc(ec, "line") : NULL;
                char *f_col = _has_col ? obj_resolve_field_alloc(ec, "column") : NULL;
                char *f_func = _has_func ? obj_resolve_field_alloc(ec, "function") : NULL;
                char *f_trace = _has_trace ? obj_resolve_field_alloc(ec, "trace") : NULL;
                pad(out, indent); fprintf(out, "{ _ltng_exc_ensure(); _ltng_exc_extra_clear();\n");
                pad(out, indent+1); fprintf(out, "_ltng_ds_set(&_ltng_exc_type, _ltng_exc_s(%s));\n", f_type);
                pad(out, indent+1); fprintf(out, "_ltng_ds_set(&_ltng_exc_msg, _ltng_exc_s(%s));\n", f_msg);
                if (_has_value) pad(out, indent+1), fprintf(out, "_ltng_ds_set(&_ltng_exc_value, _ltng_exc_s(%s));\n", f_value);
                else pad(out, indent+1), fprintf(out, "_ltng_ds_set(&_ltng_exc_value, _ltng_exc_s(%s));\n", f_msg);
                if (_has_line) pad(out, indent+1), fprintf(out, "_ltng_exc_line = atoi(_ltng_exc_s(%s));\n", f_line);
                else pad(out, indent+1), fprintf(out, "_ltng_exc_line = %d;\n", node->line);
                if (_has_col) pad(out, indent+1), fprintf(out, "_ltng_exc_col = atoi(_ltng_exc_s(%s));\n", f_col);
                else pad(out, indent+1), fprintf(out, "_ltng_exc_col = %d;\n", node->col);
                if (_has_func) pad(out, indent+1), fprintf(out, "_ltng_ds_set(&_ltng_exc_func, _ltng_exc_s(%s));\n", f_func);
                else pad(out, indent+1), fprintf(out, "_ltng_ds_set(&_ltng_exc_func, \"\");\n");
                if (_has_trace) pad(out, indent+1), fprintf(out, "_ltng_ds_set(&_ltng_exc_trace, _ltng_exc_s(%s));\n", f_trace);
                else pad(out, indent+1), fprintf(out, "_ltng_ds_set(&_ltng_exc_trace, \"\");\n");
                if (_es) for (int _i=0;_i<_es->count;_i++) {
                    const char *_fn = _es->fields[_i].name;
                    if (strcmp(_fn,"type")==0||strcmp(_fn,"message")==0||strcmp(_fn,"value")==0||
                        strcmp(_fn,"line")==0||strcmp(_fn,"column")==0||strcmp(_fn,"function")==0||
                        strcmp(_fn,"trace")==0||strcmp(_fn,"stack")==0) continue;
                    char *_fv = obj_resolve_field_alloc(ec, _fn);
                    pad(out, indent+1); fprintf(out, "_ltng_exc_extra_set(\"%s\", _ltng_exc_s(%s));\n", _fn, _fv);
                    free(_fv);
                }
                pad(out, indent+1); fprintf(out, "if (!_ltng_try_top) _ltng_uncaught();\n");
                pad(out, indent+1); fprintf(out, "longjmp(_ltng_try_top->env, 1); }\n");
                free(f_type); free(f_msg); free(f_value); free(f_line); free(f_col); free(f_func); free(f_trace);
            } else {
                const char *type_expr = node->name[0] ? node->name : "\"Error\"";
                const char *msg_expr = node->value[0] ? node->value : "\"\"";
                if (node->var_type == TYPE_INT) {
                    pad(out, indent);
                    fprintf(out, "{ char _ltng_tm[64]; snprintf(_ltng_tm, sizeof(_ltng_tm), \"%%lld\", (long long)(%s)); _ltng_throw_value(%s, _ltng_tm, %d, %d); }\n",
                        msg_expr, type_expr, node->line, node->col);
                } else if ((node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM)) {
                    pad(out, indent);
                    fprintf(out, "{ char _ltng_tm[64]; snprintf(_ltng_tm, sizeof(_ltng_tm), \"%%g\", (double)(%s)); _ltng_throw_value(%s, _ltng_tm, %d, %d); }\n",
                        msg_expr, type_expr, node->line, node->col);
                } else {
                    pad(out, indent);
                    fprintf(out, "_ltng_throw_value(%s, %s, %d, %d);\n",
                        type_expr, msg_expr, node->line, node->col);
                }
            }
            break;
        }
        case NODE_EXIT: {
            const char *ev = node->value[0] ? node->value : "0";
            if (g_cleanup_count > 0) {
                pad(out, indent); fprintf(out, "{\n");
                if ((node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM))
                    pad(out, indent + 1), fprintf(out, "int _ltng_ec = (int)(%s);\n", ev);
                else
                    pad(out, indent + 1), fprintf(out, "int _ltng_ec = (int)(long long)(%s);\n", ev);
                emit_cleanup_unwind(out, table, indent + 1, 0);
                pad(out, indent + 1); fprintf(out, "_ltng_locals_pop_frame();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_at_pop_frame();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_roots_pop_frame();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_locals_pop_frame();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_at_pop_frame();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_roots_pop_frame();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_cap_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_cap_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_locals_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_at_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_roots_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_arena_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_handles_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "exit(_ltng_ec);\n");
                pad(out, indent); fprintf(out, "}\n");
            } else {
                pad(out, indent); fprintf(out, "{\n");
                if ((node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM))
                    pad(out, indent + 1), fprintf(out, "int _ltng_ec = (int)(%s);\n", ev);
                else
                    pad(out, indent + 1), fprintf(out, "int _ltng_ec = (int)(long long)(%s);\n", ev);
                pad(out, indent + 1); fprintf(out, "_ltng_locals_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_at_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_roots_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_arena_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "_ltng_handles_cleanup();\n");
                pad(out, indent + 1); fprintf(out, "exit(_ltng_ec);\n");
                pad(out, indent); fprintf(out, "}\n");
            }
            break;
        }
        case NODE_CALL: {
            if (node->is_expr && node->value[0] != '\0') {
                pad(out, indent);
                fprintf(out, "%s;\n", node->value);
                break;
            }
            /* base-assign call statement: receiver = func(receiver, args...)
               Used when the function's first parameter is named "base" and it
               is called via UFCS (receiver.method(args)). The return value is
               written back to the receiver variable. */
            if (node->is_base_assign && node->args && node->args->value[0] != '\0') {
                const char *recv = node->args->value;
                if (node->args->var_type == TYPE_ARRAY) {
                    char *arrname = _ltng_cfmt("%s__ah->d", recv);
                    pad(out, indent);
                    fprintf(out, "{ _ltng_ah *__ah = _ltng_ah_unbox(");
                    emit_call_expr(out, node);
                    fprintf(out, "); if (__ah) { _ltng_arr_copy(__ah->d,&%s,&%s__ah->len,&%s__ah->cap,__ah->len); } }\n",
                        arrname, node->args->value, node->args->value);
                    free(arrname);
                } else {
                    pad(out, indent);
                    fprintf(out, "_ltng_ds_set(&%s, ", recv);
                    emit_call_expr(out, node);
                    fprintf(out, ");\n");
                }
                break;
            }
            /* call statement - invoke and discard result */
            {
                /* #3 sync: for schema-known plain-var args, pass canonical objh snapshot and sync back after call */
                int _has_sync = 0;
                if (node->args && strcmp(node->name, "__ltng_indirect") != 0 && !node->rest_args) {
                    for (ASTNode *_sa = node->args; _sa; _sa=_sa->next) {
                        if (_sa->is_variable && _sa->value[0] && obj_lookup(_sa->value)) { _has_sync = 1; break; }
                    }
                }
                ASTNode *_sfn = _has_sync ? cg_find_fn_by_cname(node->name) : NULL;
                if (_sfn && _sfn->is_variadic) _has_sync = 0; /* keep simple */
                if (_has_sync) {
                    int cline = node->line > 0 ? node->line : 1;
                    int ccol = node->col > 0 ? node->col : 1;
                    pad(out, indent); fprintf(out, "{\n");
                    /* build sync handles */
                    int _ai=0;
                    for (ASTNode *_sa=node->args; _sa; _sa=_sa->next,_ai++){
                        ObjSchema *_osc = (_sa->is_variable && _sa->value[0]) ? obj_lookup(_sa->value) : NULL;
                        if(!_osc) continue;
                        pad(out, indent+1); fprintf(out, "_ltng_objh *__osync_%d = _ltng_objh_new(%d);\n", _ai, _osc->count);
                        for(int _oi=0; _oi<_osc->count; _oi++){
                            char *_fv = obj_resolve_field_alloc(_sa->value, _osc->fields[_oi].name);
                            if (_osc->fields[_oi].type == TYPE_OBJECT) {
                                ObjSchema *_sub = obj_lookup(_fv);
                                if (_sub) {
                                    pad(out, indent+1); fprintf(out, "{ _ltng_objh *__sh=_ltng_objh_new(%d);", _sub->count);
                                    for(int _si=0; _si<_sub->count; _si++){
                                        char *_sf = obj_resolve_field_alloc(_fv, _sub->fields[_si].name);
                                        fprintf(out, " _ltng_objh_set(__sh,\"%s\",%s?%s:\"\");", _sub->fields[_si].name, _sf, _sf);
                                        free(_sf);
                                    }
                                    fprintf(out, " char *__sb=_ltng_objh_box(__sh); _ltng_objh_set(__osync_%d,\"%s\",__sb); }\n", _ai, _osc->fields[_oi].name);
                                } else {
                                    pad(out, indent+1); fprintf(out, "_ltng_objh_set(__osync_%d,\"%s\",%s?%s:\"\");\n", _ai, _osc->fields[_oi].name, _fv, _fv);
                                }
                            } else {
                                pad(out, indent+1); fprintf(out, "_ltng_objh_set(__osync_%d,\"%s\",%s?%s:\"\");\n", _ai, _osc->fields[_oi].name, _fv, _fv);
                            }
                            free(_fv);
                        }
                    }
                    /* emit call */
                    pad(out, indent+1);
                    int _ret_arr = _cg_call_returns_array(node->name);
                    if (_ret_arr) {
                        fprintf(out, "{ _ltng_ah *_dc = _ltng_ah_unbox(");
                    }
                    fprintf(out, "_ltng_v_cstr(%s(_ltng_v_null(), %d, %d", node->name, cline, ccol);
                    if (_sfn && _sfn->capture_count > 0) {
                        for (int ci = 0; ci < _sfn->capture_count; ci++)
                            fprintf(out, ", _ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s))", _sfn->captures[ci]);
                    }
                    /* args */
                    _ai=0;
                    for (ASTNode *_sa=node->args; _sa; _sa=_sa->next,_ai++){
                        fputs(", ", out);
                        ObjSchema *_osc = (_sa->is_variable && _sa->value[0]) ? obj_lookup(_sa->value) : NULL;
                        if(_osc){
                            fprintf(out, "_ltng_v_from_cstr(_ltng_objh_box(__osync_%d))", _ai);
                        } else {
                            int na = _cg_call_param_is_array(node->name, _ai);
                            emit_arg_expr(out, _sa, na);
                        }
                    }
                    fprintf(out, "))");
                    if (_ret_arr) fprintf(out, "); _ltng_ah_free(_dc); }");
                    fprintf(out, ";\n");
                    /* sync back */
                    _ai=0;
                    for (ASTNode *_sa=node->args; _sa; _sa=_sa->next,_ai++){
                        ObjSchema *_osc = (_sa->is_variable && _sa->value[0]) ? obj_lookup(_sa->value) : NULL;
                        if(!_osc) continue;
                        for(int _oi=0; _oi<_osc->count; _oi++){
                            char *_fv = obj_resolve_field_alloc(_sa->value, _osc->fields[_oi].name);
                            if (_osc->fields[_oi].type == TYPE_OBJECT) {
                                ObjSchema *_sub = obj_lookup(_fv);
                                if (_sub) {
                                    pad(out, indent+1); fprintf(out, "{ _ltng_objh *__ohs=_ltng_objh_unbox(_ltng_objh_get(__osync_%d,\"%s\")); if(__ohs){\n", _ai, _osc->fields[_oi].name);
                                    for(int _si=0; _si<_sub->count; _si++){
                                        char *_sf = obj_resolve_field_alloc(_fv, _sub->fields[_si].name);
                                        pad(out, indent+2); fprintf(out, "_ltng_ds_set(&%s, _ltng_objh_get(__ohs,\"%s\"));\n", _sf, _sub->fields[_si].name);
                                        free(_sf);
                                    }
                                    pad(out, indent+1); fprintf(out, "} }\n");
                                } else {
                                    pad(out, indent+1); fprintf(out, "_ltng_ds_set(&%s, _ltng_objh_get(__osync_%d,\"%s\"));\n", _fv, _ai, _osc->fields[_oi].name);
                                }
                            } else {
                                pad(out, indent+1); fprintf(out, "_ltng_ds_set(&%s, _ltng_objh_get(__osync_%d,\"%s\"));\n", _fv, _ai, _osc->fields[_oi].name);
                            }
                            free(_fv);
                        }
                    }
                    pad(out, indent); fprintf(out, "}\n");
                } else {
                    pad(out, indent);
                    if (node->var_type == TYPE_ARRAY) {
                        /* Array-returning calls: unbox and free the ah; the boxed string is arena-managed. */
                        fprintf(out, "{ _ltng_ah *_dc = _ltng_ah_unbox(");
                        emit_call_expr(out, node);
                        fprintf(out, "); _ltng_ah_free(_dc); }\n");
                    } else {
                        emit_call_expr(out, node);
                        fprintf(out, ";\n");
                    }
                }
            }
            break;
        }
        default:
            break;
    }
}

static void emit_block(FILE *out, ASTNode *node, SymbolTable *table, int indent) {
    for (ASTNode *cur = node; cur; cur = cur->next) {
        if (codegen_log && codegen_log->enabled && codegen_log->file) {
            char *buf = NULL;
            size_t buflen = 0;
            FILE *mem = open_memstream(&buf, &buflen);
            if (mem) {
                codegen_statement(mem, cur, table, indent);
                fflush(mem);
                fclose(mem);
                if (buf) {
                    fputs(buf, out);
                    log_emitted_node(codegen_log->src_file, cur, buf);
                    free(buf);
                } else {
                    codegen_statement(out, cur, table, indent);
                }
            } else {
                codegen_statement(out, cur, table, indent);
            }
        } else {
            codegen_statement(out, cur, table, indent);
        }
    }
}


static ASTNode *find_function_by_cname(ASTNode *fns, const char *cname) {
    for (ASTNode *fn = fns; fn; fn = fn->next) {
        if (strcmp(fn->name, cname) == 0) return fn;
    }
    return NULL;
}

typedef struct {
    char *fn_name;
    int param_index;
    char *arg_var;
} ParamSchema;
static ParamSchema *g_param_schemas = NULL;
static int g_param_schema_count = 0;
static int g_param_schema_cap = 0;

static void record_param_schema(ASTNode *call, ASTNode *fns) {
    ASTNode *fn = find_function_by_cname(fns, call->name);
    if (!fn) return;
    int pidx = 0;
    for (ASTNode *p = fn->params, *a = call->args; p && a; p = p->next, a = a->next, pidx++) {
        if (a->is_variable && a->value[0] != '\0' && obj_lookup(a->value)) {
            int dup = 0;
            for (int i = 0; i < g_param_schema_count; i++) {
                if (strcmp(g_param_schemas[i].fn_name, fn->name) == 0 &&
                    g_param_schemas[i].param_index == pidx &&
                    strcmp(g_param_schemas[i].arg_var, a->value) == 0) { dup = 1; break; }
            }
            if (dup) continue;
            if (g_param_schema_count >= g_param_schema_cap) {
                int nc = g_param_schema_cap ? g_param_schema_cap * 2 : 64;
                ParamSchema *ns = (ParamSchema*)realloc(g_param_schemas, nc * sizeof(ParamSchema));
                if (!ns) return;
                for (int j = g_param_schema_cap; j < nc; j++) { ns[j].fn_name = NULL; ns[j].arg_var = NULL; ns[j].param_index = 0; }
                g_param_schemas = ns; g_param_schema_cap = nc;
            }
            ParamSchema *e = &g_param_schemas[g_param_schema_count++];
            e->fn_name = ltng_strdup(fn->name ? fn->name : "");
            e->param_index = pidx;
            e->arg_var = ltng_strdup(a->value ? a->value : "");
        }
    }
}

static void traverse_record_param_schemas(ASTNode *node, ASTNode *fns) {
    if (!node) return;
    if (node->type == NODE_CALL) {
        record_param_schema(node, fns);
    }
    traverse_record_param_schemas(node->body, fns);
    traverse_record_param_schemas(node->orelse, fns);
    traverse_record_param_schemas(node->cases, fns);
    traverse_record_param_schemas(node->else_body, fns);
    traverse_record_param_schemas(node->params, fns);
    traverse_record_param_schemas(node->args, fns);
    traverse_record_param_schemas(node->next, fns);
}

/* Merge all object schemas recorded for a function parameter into a combined schema.
   Returns the number of fields in the combined schema. */
static int merge_param_schemas(ObjSchema *combined, const char *fn_name, int param_index) {
    memset(combined, 0, sizeof(ObjSchema));
    combined->var = ltng_strdup(fn_name ? fn_name : "");
    combined->default_val = ltng_strdup("");
    combined->fields = NULL; combined->count = 0; combined->cap = 0;
    for (int i = 0; i < g_param_schema_count; i++) {
        if (strcmp(g_param_schemas[i].fn_name, fn_name) != 0)
            continue;
        if (g_param_schemas[i].param_index != param_index)
            continue;
        ObjSchema *sc = obj_lookup(g_param_schemas[i].arg_var);
        if (!sc) continue;
        for (int fi = 0; fi < sc->count; fi++) {
            int dup = 0;
            for (int k = 0; k < combined->count; k++) {
                if (strcmp(combined->fields[k].name, sc->fields[fi].name) == 0) { dup = 1; break; }
            }
            if (dup) continue;
            if (combined->count >= combined->cap) {
                int nc = combined->cap ? combined->cap * 2 : 8;
                ObjField *nf = (ObjField*)realloc(combined->fields, nc * sizeof(ObjField));
                if (!nf) break;
                for (int j = combined->cap; j < nc; j++) { nf[j].name = ltng_strdup(""); nf[j].value = ltng_strdup(""); nf[j].type = TYPE_NULL; nf[j].array_elem_count=0; nf[j].array_dim_count=0; nf[j].array_dims=NULL; nf[j].array_elem_type=TYPE_NULL; }
                combined->fields = nf; combined->cap = nc;
            }
            ObjField *dst = &combined->fields[combined->count];
            free(dst->name); dst->name = ltng_strdup(sc->fields[fi].name ? sc->fields[fi].name : "");
            free(dst->value); dst->value = ltng_strdup(sc->fields[fi].value ? sc->fields[fi].value : "");
            dst->type = sc->fields[fi].type;
            dst->array_elem_count = sc->fields[fi].array_elem_count;
            dst->array_dim_count = sc->fields[fi].array_dim_count;
            dst->array_elem_type = sc->fields[fi].array_elem_type;
            free(dst->array_dims); dst->array_dims = NULL;
            if (sc->fields[fi].array_dim_count > 0 && sc->fields[fi].array_dims) {
                dst->array_dims = (int*)malloc(sizeof(int)*sc->fields[fi].array_dim_count);
                if (dst->array_dims) memcpy(dst->array_dims, sc->fields[fi].array_dims, sizeof(int)*sc->fields[fi].array_dim_count);
            }
            combined->count++;
        }
    }
    return combined->count;
}

void codegen(Program *program, SymbolTable *table, FILE *out, ErrorState *errors) {
    codegen_errors = errors;
    codegen_table = table;
    g_codegen_program_fns = program->functions;
    for (int _i=0; _i<g_obj_fields_declared_count; _i++) free(g_obj_fields_declared[_i]);
    g_obj_fields_declared_count = 0;

    /* Pre-pass: record object schemas passed to function parameters at all call sites */
    if (program->functions) {
        traverse_record_param_schemas(program->head, program->functions);
        for (ASTNode *fn = program->functions; fn; fn = fn->next) {
            traverse_record_param_schemas(fn->body, program->functions);
        }
    }

    fprintf(out, "#define _GNU_SOURCE\n");
    fprintf(out, "#include <stdio.h>\n");
    fprintf(out, "#include <string.h>\n");
    fprintf(out, "#include <stdlib.h>\n");
    fprintf(out, "#include <stdarg.h>\n");
    fprintf(out, "#include <stdint.h>\n");
    fprintf(out, "#include <ctype.h>\n");
    fprintf(out, "#include <setjmp.h>\n");
    fprintf(out, "#include <math.h>\n");
    fprintf(out, "static const char *_ltng_src_file = \"");
    write_c_string_raw(out, (errors && errors->filename) ? errors->filename : "<input>");
    fprintf(out, "\";\n");
    /* Dynamic string/value runtime helpers (no fixed 256-byte truncation for values). */
    fprintf(out, "static char *_ltng_ds_new(const char *s){ if(!s) s=\"\"; size_t n=strlen(s)+1; char *p=(char*)malloc(n); if(!p) return NULL; memcpy(p,s,n); return p; }\n");
    fprintf(out, "static char **_ltng_locals=NULL; static int _ltng_locals_len=0,_ltng_locals_cap=0; static int *_ltng_locals_frames=NULL; static int _ltng_locals_fdepth=0,_ltng_locals_fcap=0;\n");
    fprintf(out, "static int _ltng_mem_debug = -1; static int _ltng_mem_debug_on(void){ if(_ltng_mem_debug==-1){ const char *e=getenv(\"LTNG_MEM_DEBUG\"); if(!e||!e[0]||strcmp(e,\"0\")==0) _ltng_mem_debug=0; else if(strcmp(e,\"2\")==0) _ltng_mem_debug=2; else _ltng_mem_debug=1; } return _ltng_mem_debug; }\n");
    fprintf(out, "static void _ltng_locals_push_frame(void){ if(_ltng_locals_fdepth>=_ltng_locals_fcap){ int nc=_ltng_locals_fcap?_ltng_locals_fcap*2:64; int *nf=(int*)realloc(_ltng_locals_frames,nc*sizeof(int)); if(!nf) return; _ltng_locals_frames=nf; _ltng_locals_fcap=nc; } _ltng_locals_frames[_ltng_locals_fdepth++]=_ltng_locals_len; }\n");
    fprintf(out, "static void _ltng_locals_track(char *p){ if(!p) return; for(int i=0;i<_ltng_locals_len;i++){ if(_ltng_locals[i]==p) return; } if(_ltng_locals_len>=_ltng_locals_cap){ int nc=_ltng_locals_cap?_ltng_locals_cap*2:64; char **na=(char**)realloc(_ltng_locals,nc*sizeof(char*)); if(!na) return; _ltng_locals=na; _ltng_locals_cap=nc; } _ltng_locals[_ltng_locals_len++]=p; }\n");
    fprintf(out, "static void _ltng_locals_update(char *oldp, char *newp){ if(oldp==newp) return; for(int i=0;i<_ltng_locals_len;i++){ if(_ltng_locals[i]==oldp){ _ltng_locals[i]=newp; return; } } }\n");
    fprintf(out, "static void _ltng_locals_untrack(char *p){ if(!p) return; for(int i=_ltng_locals_len-1;i>=0;i--){ if(_ltng_locals[i]==p){ _ltng_locals[i]=_ltng_locals[_ltng_locals_len-1]; _ltng_locals_len--; return; } } }\n");
    fprintf(out, "typedef struct _ltng_ah _ltng_ah;\n");
    fprintf(out, "static _ltng_ah *_ltng_ah_retain(_ltng_ah *h);\n");
    fprintf(out, "static void _ltng_ah_release(_ltng_ah *h);\n");
    fprintf(out, "static void _ltng_elem_release(char *s);\n");
    fprintf(out, "static void _ltng_handle_retain(const char *s);\n");
    fprintf(out, "static void _ltng_roots_track(void **slot, int kind);\n");
    fprintf(out, "static void _ltng_root_pin(void **slot, int kind);\n");
    fprintf(out, "typedef struct _ltng_objh _ltng_objh;\n");
    fprintf(out, "static _ltng_ah *_ltng_ah_unbox(const char *s);\n");
    fprintf(out, "static _ltng_objh *_ltng_objh_retain(_ltng_objh *o);\n");
    fprintf(out, "static _ltng_objh *_ltng_objh_unbox(const char *s);\n");
    fprintf(out, "static char **_ltng_arena=NULL; static int _ltng_arena_len=0,_ltng_arena_cap=0; static int *_ltng_arena_frames=NULL; static int _ltng_arena_fdepth=0,_ltng_arena_fcap=0;\n");    fprintf(out, "static char **_ltng_vstrs=NULL; static int _ltng_vstrs_len=0,_ltng_vstrs_cap=0;\n");
    fprintf(out, "static void _ltng_locals_pop_frame(void){ int base=0; if(_ltng_locals_fdepth>0){ _ltng_locals_fdepth--; base=_ltng_locals_frames[_ltng_locals_fdepth]; } for(int i=base;i<_ltng_locals_len;i++){ if(_ltng_locals[i]){ char *_lp=_ltng_locals[i]; for(int j=0;j<_ltng_arena_len;j++){ if(_ltng_arena[j]==_lp) _ltng_arena[j]=NULL; } for(int k=i+1;k<_ltng_locals_len;k++){ if(_ltng_locals[k]==_lp) _ltng_locals[k]=NULL; } _ltng_elem_release(_lp); free(_lp); _ltng_locals[i]=NULL; } } _ltng_locals_len=base; }\n");
    fprintf(out, "static void _ltng_locals_restore(int len, int fdepth){ if(len<0) len=0; if(len>_ltng_locals_len) len=_ltng_locals_len; for(int i=len;i<_ltng_locals_len;i++){ if(_ltng_locals[i]){ char *_lp=_ltng_locals[i]; for(int j=0;j<_ltng_arena_len;j++){ if(_ltng_arena[j]==_lp) _ltng_arena[j]=NULL; } for(int k=i+1;k<_ltng_locals_len;k++){ if(_ltng_locals[k]==_lp) _ltng_locals[k]=NULL; } _ltng_elem_release(_lp); free(_lp); _ltng_locals[i]=NULL; } } _ltng_locals_len=len; _ltng_locals_fdepth=fdepth; }\n");
    fprintf(out, "static void _ltng_locals_cleanup(void){ for(int i=0;i<_ltng_locals_len;i++){ if(_ltng_locals[i]){ char *_lp=_ltng_locals[i]; for(int j=0;j<_ltng_arena_len;j++){ if(_ltng_arena[j]==_lp) _ltng_arena[j]=NULL; } for(int k=i+1;k<_ltng_locals_len;k++){ if(_ltng_locals[k]==_lp) _ltng_locals[k]=NULL; } _ltng_elem_release(_lp); free(_lp); _ltng_locals[i]=NULL; } } free(_ltng_locals); _ltng_locals=NULL; _ltng_locals_len=0; _ltng_locals_cap=0; free(_ltng_locals_frames); _ltng_locals_frames=NULL; _ltng_locals_fdepth=0; _ltng_locals_fcap=0; }\n");
    /* Capture-box sync: captured mutable vars are shared via char** boxes. */
    fprintf(out, "static char ***_ltng_cap_locals=NULL; static char ***_ltng_cap_boxes=NULL; static int _ltng_cap_len=0,_ltng_cap_cap=0; static int *_ltng_cap_frames=NULL; static int _ltng_cap_fdepth=0,_ltng_cap_fcap=0;\n");
    fprintf(out, "static void _ltng_cap_push_frame(void){ if(_ltng_cap_fdepth>=_ltng_cap_fcap){ int nc=_ltng_cap_fcap?_ltng_cap_fcap*2:64; int *nf=(int*)realloc(_ltng_cap_frames,nc*sizeof(int)); if(!nf) return; _ltng_cap_frames=nf; _ltng_cap_fcap=nc; } _ltng_cap_frames[_ltng_cap_fdepth++]=_ltng_cap_len; }\n");
    fprintf(out, "static void _ltng_cap_track(char **local_slot, char **box){ if(!local_slot||!box) return; _ltng_roots_track((void**)local_slot, 1); _ltng_roots_track((void**)box, 1); if(_ltng_cap_len>=_ltng_cap_cap){ int nc=_ltng_cap_cap?_ltng_cap_cap*2:32; char ***nl=(char***)realloc(_ltng_cap_locals,nc*sizeof(char**)); char ***nb=(char***)realloc(_ltng_cap_boxes,nc*sizeof(char**)); if(!nl||!nb) return; _ltng_cap_locals=nl; _ltng_cap_boxes=nb; _ltng_cap_cap=nc; } _ltng_cap_locals[_ltng_cap_len]=local_slot; _ltng_cap_boxes[_ltng_cap_len]=box; _ltng_cap_len++; }\n");
    fprintf(out, "static void _ltng_cap_sync_slot(char **slot){ if(!slot) return; for(int i=0;i<_ltng_cap_len;i++){ if(_ltng_cap_locals[i]==slot && _ltng_cap_boxes[i]) *_ltng_cap_boxes[i]=*slot; } }\n");
    fprintf(out, "static void _ltng_cap_pop_frame(void){ int base=0; if(_ltng_cap_fdepth>0){ _ltng_cap_fdepth--; base=_ltng_cap_frames[_ltng_cap_fdepth]; } _ltng_cap_len=base; }\n");
    fprintf(out, "static void _ltng_cap_restore(int len, int fdepth){ if(len<0) len=0; if(len>_ltng_cap_len) len=_ltng_cap_len; _ltng_cap_len=len; _ltng_cap_fdepth=fdepth; }\n");
    fprintf(out, "static char ***_ltng_cap_all=NULL; static int _ltng_cap_all_n=0,_ltng_cap_all_c=0;\n");
    fprintf(out, "static void _ltng_cap_all_add(char **b){ if(!b) return; for(int i=0;i<_ltng_cap_all_n;i++) if(_ltng_cap_all[i]==b) return; if(_ltng_cap_all_n>=_ltng_cap_all_c){ int nc=_ltng_cap_all_c?_ltng_cap_all_c*2:32; char ***nb=(char***)realloc(_ltng_cap_all,nc*sizeof(char**)); if(!nb) return; _ltng_cap_all=nb; _ltng_cap_all_c=nc; } _ltng_cap_all[_ltng_cap_all_n++]=b; }\n");
    fprintf(out, "static void _ltng_cap_cleanup(void){ for(int i=0;i<_ltng_cap_all_n;i++){ char **b=_ltng_cap_all[i]; if(!b) continue; if(*b){ char *_bp=*b; for(int j=0;j<_ltng_locals_len;j++){ if(_ltng_locals[j]==_bp) _ltng_locals[j]=NULL; } _ltng_elem_release(_bp); free(_bp); *b=NULL; } free(b); } free(_ltng_cap_all); _ltng_cap_all=NULL; _ltng_cap_all_n=0; _ltng_cap_all_c=0; free(_ltng_cap_locals); free(_ltng_cap_boxes); _ltng_cap_locals=NULL; _ltng_cap_boxes=NULL; _ltng_cap_len=0; _ltng_cap_cap=0; free(_ltng_cap_frames); _ltng_cap_frames=NULL; _ltng_cap_fdepth=0; _ltng_cap_fcap=0; }\n");
    fprintf(out, "static char **_ltng_cap_mkbox(char **local){ if(local){ for(int i=_ltng_cap_len-1;i>=0;i--){ if(_ltng_cap_locals[i]==local && _ltng_cap_boxes[i]) return _ltng_cap_boxes[i]; } } char **b=(char**)malloc(sizeof(char*)); if(!b) return NULL; *b=local?(*local?_ltng_ds_new(*local):_ltng_ds_new(\"\")): _ltng_ds_new(\"\"); _ltng_cap_track(local,b); _ltng_cap_all_add(b); return b; }\n");    fprintf(out, "typedef struct { void **slot; int kind; } _LtngRoot;\n");
    fprintf(out, "static _LtngRoot *_ltng_roots=NULL; static int _ltng_roots_len=0,_ltng_roots_cap=0; static int *_ltng_roots_frames=NULL; static int _ltng_roots_fdepth=0,_ltng_roots_fcap=0;\n");
    fprintf(out, "static void _ltng_roots_push_frame(void){ if(_ltng_roots_fdepth>=_ltng_roots_fcap){ int nc=_ltng_roots_fcap?_ltng_roots_fcap*2:64; int *nf=(int*)realloc(_ltng_roots_frames,nc*sizeof(int)); if(!nf) return; _ltng_roots_frames=nf; _ltng_roots_fcap=nc; } _ltng_roots_frames[_ltng_roots_fdepth++]=_ltng_roots_len; }\n");
    fprintf(out, "static void _ltng_roots_track(void **slot, int kind){ if(!slot) return; for(int i=0;i<_ltng_roots_len;i++){ if(_ltng_roots[i].slot==slot) return; } if(_ltng_roots_len>=_ltng_roots_cap){ int nc=_ltng_roots_cap?_ltng_roots_cap*2:64; _LtngRoot *nr=(_LtngRoot*)realloc(_ltng_roots,nc*sizeof(_LtngRoot)); if(!nr) return; _ltng_roots=nr; _ltng_roots_cap=nc; } _ltng_roots[_ltng_roots_len].slot=slot; _ltng_roots[_ltng_roots_len].kind=kind; _ltng_roots_len++; }\n");    fprintf(out, "static _LtngRoot *_ltng_proots=NULL; static int _ltng_proots_len=0,_ltng_proots_cap=0; static void _ltng_root_pin(void **slot,int kind){ if(!slot) return; _ltng_roots_track(slot,kind); for(int i=0;i<_ltng_proots_len;i++){ if(_ltng_proots[i].slot==slot) return; } if(_ltng_proots_len>=_ltng_proots_cap){ int nc=_ltng_proots_cap?_ltng_proots_cap*2:32; _LtngRoot *nr=(_LtngRoot*)realloc(_ltng_proots,nc*sizeof(_LtngRoot)); if(!nr) return; _ltng_proots=nr; _ltng_proots_cap=nc; } _ltng_proots[_ltng_proots_len].slot=slot; _ltng_proots[_ltng_proots_len].kind=kind; _ltng_proots_len++; }\n");
    fprintf(out, "static void _ltng_locals_track_slot(char **slot){ if(!slot) return; _ltng_roots_track((void**)slot, 1); _ltng_locals_track(*slot); }\n");
    fprintf(out, "static void _ltng_roots_pop_frame(void){ int base=0; if(_ltng_roots_fdepth>0){ _ltng_roots_fdepth--; base=_ltng_roots_frames[_ltng_roots_fdepth]; } _ltng_roots_len=base; }\n");
    fprintf(out, "static void _ltng_roots_reset_frame(void){ int base=(_ltng_roots_fdepth>0)?_ltng_roots_frames[_ltng_roots_fdepth-1]:0; _ltng_roots_len=base; }\n");
    fprintf(out, "static void _ltng_roots_restore(int len, int fdepth){ if(len<0) len=0; if(len>_ltng_roots_len) len=_ltng_roots_len; _ltng_roots_len=len; _ltng_roots_fdepth=fdepth; }\n");
    fprintf(out, "static void _ltng_roots_cleanup(void){ free(_ltng_roots); _ltng_roots=NULL; _ltng_roots_len=0; _ltng_roots_cap=0; free(_ltng_roots_frames); _ltng_roots_frames=NULL; _ltng_roots_fdepth=0; _ltng_roots_fcap=0; }\n");

    fprintf(out, "typedef struct { _ltng_ah **slot; _ltng_ah *h; int persistent; } _LtngArrTrack;\n");
    fprintf(out, "static _LtngArrTrack *_ltng_at=NULL; static int _ltng_at_len=0,_ltng_at_cap=0; static int *_ltng_at_frames=NULL; static int _ltng_at_fdepth=0,_ltng_at_fcap=0;\n");
    fprintf(out, "static void _ltng_at_push_frame(void){ if(_ltng_at_fdepth>=_ltng_at_fcap){ int nc=_ltng_at_fcap?_ltng_at_fcap*2:64; int *nf=(int*)realloc(_ltng_at_frames,nc*sizeof(int)); if(!nf) return; _ltng_at_frames=nf; _ltng_at_fcap=nc; } _ltng_at_frames[_ltng_at_fdepth++]=_ltng_at_len; }\n");
    fprintf(out, "static void _ltng_at_track(_ltng_ah **slot){ if(!slot) return; _ltng_roots_track((void**)slot, 2); for(int _i=0;_i<_ltng_at_len;_i++){ if(_ltng_at[_i].slot==slot){ _ltng_at[_i].h=*slot; return; } } if(_ltng_at_len>=_ltng_at_cap){ int nc=_ltng_at_cap?_ltng_at_cap*2:64; _LtngArrTrack *na=(_LtngArrTrack*)realloc(_ltng_at,nc*sizeof(_LtngArrTrack)); if(!na) return; _ltng_at=na; _ltng_at_cap=nc; } _ltng_at[_ltng_at_len].slot=slot; _ltng_at[_ltng_at_len].h=*slot; _ltng_at[_ltng_at_len].persistent=0; _ltng_at_len++; }\n");
    fprintf(out, "static void _ltng_at_track_pin(_ltng_ah **slot){ if(!slot) return; _ltng_roots_track((void**)slot, 2); for(int _i=0;_i<_ltng_at_len;_i++){ if(_ltng_at[_i].slot==slot){ _ltng_at[_i].h=*slot; _ltng_at[_i].persistent=1; return; } } if(_ltng_at_len>=_ltng_at_cap){ int nc=_ltng_at_cap?_ltng_at_cap*2:64; _LtngArrTrack *na=(_LtngArrTrack*)realloc(_ltng_at,nc*sizeof(_LtngArrTrack)); if(!na) return; _ltng_at=na; _ltng_at_cap=nc; } _ltng_at[_ltng_at_len].slot=slot; _ltng_at[_ltng_at_len].h=*slot; _ltng_at[_ltng_at_len].persistent=1; _ltng_at_len++; }\n");
    fprintf(out, "static void _ltng_at_pop_frame(void){ int base=0; if(_ltng_at_fdepth>0){ _ltng_at_fdepth--; base=_ltng_at_frames[_ltng_at_fdepth]; } int w=base; for(int i=base;i<_ltng_at_len;i++){ if(_ltng_at[i].persistent){ if(w!=i) _ltng_at[w]=_ltng_at[i]; w++; continue; } _ltng_ah *_h=_ltng_at[i].h; _ltng_at[i].slot=NULL; _ltng_at[i].h=NULL; _ltng_at[i].persistent=0; if(_h) _ltng_ah_release(_h); } _ltng_at_len=w; }\n");
    fprintf(out, "static void _ltng_at_reset_frame(void){ int base=(_ltng_at_fdepth>0)?_ltng_at_frames[_ltng_at_fdepth-1]:0; for(int i=_ltng_at_len-1;i>=base;i--){ _ltng_ah *_h=_ltng_at[i].h; _ltng_at[i].slot=NULL; _ltng_at[i].h=NULL; if(_h) _ltng_ah_release(_h); } _ltng_at_len=base; }\n");
    fprintf(out, "static void _ltng_at_restore(int len, int fdepth){ if(len<0) len=0; if(len>_ltng_at_len) len=_ltng_at_len; for(int i=_ltng_at_len-1;i>=len;i--){ _ltng_ah *_h=_ltng_at[i].h; _ltng_at[i].slot=NULL; _ltng_at[i].h=NULL; if(_h) _ltng_ah_release(_h); } _ltng_at_len=len; _ltng_at_fdepth=fdepth; }\n");
    fprintf(out, "static void _ltng_at_cleanup(void){ for(int i=_ltng_at_len-1;i>=0;i--){ _ltng_ah *_h=_ltng_at[i].h; _ltng_at[i].slot=NULL; _ltng_at[i].h=NULL; if(_h) _ltng_ah_release(_h); } free(_ltng_at); _ltng_at=NULL; _ltng_at_len=0; _ltng_at_cap=0; free(_ltng_at_frames); _ltng_at_frames=NULL; _ltng_at_fdepth=0; _ltng_at_fcap=0; }\n");
    fprintf(out, "static void _ltng_ds_set(char **dst, const char *s){ if(!dst) return; if(!s) s=\"\"; size_t n=strlen(s)+1; char *old=*dst; if(old && (strncmp(old,\"__ltng_ah:\",10)==0||strncmp(old,\"__ltng_objh:\",12)==0)){ _ltng_elem_release(old); } _ltng_handle_retain(s); char *p=(char*)realloc(*dst,n); if(!p){ p=(char*)malloc(n); if(!p) return; } memcpy(p,s,n); *dst=p; if(p!=old) _ltng_locals_update(old,p); _ltng_cap_sync_slot(dst); }\n");
    fprintf(out, "static void _ltng_ds_append(char **dst, const char *s){ if(!dst) return; if(!s) s=\"\"; size_t a = (*dst)?strlen(*dst):0; size_t b = strlen(s); char *old=*dst; char *p=(char*)realloc(*dst,a+b+1); if(!p){ p=(char*)malloc(a+b+1); if(!p) return; if(*dst){ memcpy(p,*dst,a); } } memcpy(p+a,s,b+1); *dst=p; if(p!=old) _ltng_locals_update(old,p); _ltng_cap_sync_slot(dst); }\n");
    fprintf(out, "static char *_ltng_ds_take(char *s){ return s ? s : _ltng_ds_new(\"\"); }\n");
    fprintf(out, "static char *_ltng_ds_slot_set(char **slot, char *s){ if(!slot) { if(s) free(s); return \"\"; } char *oldp=*slot; if(oldp){ _ltng_elem_release(oldp); free(oldp); } if(!s) s=_ltng_ds_new(\"\"); _ltng_handle_retain(s); *slot=s; if(s!=oldp) _ltng_locals_update(oldp,s); _ltng_cap_sync_slot(slot); return *slot; }\n");
    fprintf(out, "static char *_ltng_ds_slot_set_cstr(char **slot, const char *s){ if(!slot) return \"\"; char *n=_ltng_ds_new(s); return _ltng_ds_slot_set(slot,n); }\n");
    fprintf(out, "static char *_ltng_ds_vfmt(const char *fmt, va_list ap){ va_list ap2; va_copy(ap2,ap); int n=vsnprintf(NULL,0,fmt,ap2); va_end(ap2); if(n<0){ return _ltng_ds_new(\"\"); } char *p=(char*)malloc((size_t)n+1); if(!p){ return _ltng_ds_new(\"\"); } va_copy(ap2,ap); vsnprintf(p,(size_t)n+1,fmt,ap2); va_end(ap2); return p; }\n");
    fprintf(out, "static char *_ltng_ds_fmt(const char *fmt, ...){ va_list ap; va_start(ap,fmt); char *p=_ltng_ds_vfmt(fmt,ap); va_end(ap); return p; }\n");
    fprintf(out, "static void _ltng_ds_setfmt(char **dst, const char *fmt, ...){ if(!dst) return; va_list ap; va_start(ap,fmt); char *p=_ltng_ds_vfmt(fmt,ap); va_end(ap); _ltng_ds_slot_set(dst,p); }\n");

    fprintf(out, "static void _ltng_arena_push_frame(void){ if(_ltng_arena_fdepth>=_ltng_arena_fcap){ int nc=_ltng_arena_fcap?_ltng_arena_fcap*2:64; int *nf=(int*)realloc(_ltng_arena_frames,nc*sizeof(int)); if(!nf) return; _ltng_arena_frames=nf; _ltng_arena_fcap=nc; } _ltng_arena_frames[_ltng_arena_fdepth++]=_ltng_arena_len; }\n");
    fprintf(out, "static void _ltng_arena_pop_frame(void){ int base=0; if(_ltng_arena_fdepth>0){ _ltng_arena_fdepth--; base=_ltng_arena_frames[_ltng_arena_fdepth]; } for(int i=base;i<_ltng_arena_len;i++){ if(_ltng_arena[i]){ char *_ap=_ltng_arena[i]; for(int j=0;j<_ltng_locals_len;j++){ if(_ltng_locals[j]==_ap) _ltng_locals[j]=NULL; } for(int k=i+1;k<_ltng_arena_len;k++){ if(_ltng_arena[k]==_ap) _ltng_arena[k]=NULL; } _ltng_elem_release(_ap); free(_ap); _ltng_arena[i]=NULL; } } _ltng_arena_len=base; }\n");
    fprintf(out, "static void _ltng_arena_restore(int len, int fdepth){ if(len<0) len=0; if(len>_ltng_arena_len) len=_ltng_arena_len; for(int i=len;i<_ltng_arena_len;i++){ if(_ltng_arena[i]){ char *_ap=_ltng_arena[i]; for(int j=0;j<_ltng_locals_len;j++){ if(_ltng_locals[j]==_ap) _ltng_locals[j]=NULL; } for(int k=i+1;k<_ltng_arena_len;k++){ if(_ltng_arena[k]==_ap) _ltng_arena[k]=NULL; } _ltng_elem_release(_ap); free(_ap); _ltng_arena[i]=NULL; } } _ltng_arena_len=len; _ltng_arena_fdepth=fdepth; }\n");
    fprintf(out, "static char *_ltng_arena_push(char *p){ if(!p) return p; if(_ltng_arena_len>=_ltng_arena_cap){ int nc=_ltng_arena_cap?_ltng_arena_cap*2:64; char **na=(char**)realloc(_ltng_arena,nc*sizeof(char*)); if(!na) return p; _ltng_arena=na; _ltng_arena_cap=nc; } _ltng_arena[_ltng_arena_len++]=p; return p; }\n");    fprintf(out, "static char *_ltng_vstr_push(char *p){ if(!p) return p; if(_ltng_vstrs_len>=_ltng_vstrs_cap){ int nc=_ltng_vstrs_cap?_ltng_vstrs_cap*2:64; char **na=(char**)realloc(_ltng_vstrs,nc*sizeof(char*)); if(!na) return p; _ltng_vstrs=na; _ltng_vstrs_cap=nc; } _ltng_vstrs[_ltng_vstrs_len++]=p; return p; }\n");
    fprintf(out, "static char *_ltng_arena_push_once(char *p){ if(!p) return p; for(int i=0;i<_ltng_arena_len;i++){ if(_ltng_arena[i]==p) return p; } return _ltng_arena_push(p); }\n");
    fprintf(out, "static void _ltng_arena_reset(void){ int base=(_ltng_arena_fdepth>0)?_ltng_arena_frames[_ltng_arena_fdepth-1]:0; for(int i=base;i<_ltng_arena_len;i++){ if(_ltng_arena[i]){ char *_ap=_ltng_arena[i]; for(int j=0;j<_ltng_locals_len;j++){ if(_ltng_locals[j]==_ap) _ltng_locals[j]=NULL; } for(int k=i+1;k<_ltng_arena_len;k++){ if(_ltng_arena[k]==_ap) _ltng_arena[k]=NULL; } _ltng_elem_release(_ap); free(_ap); _ltng_arena[i]=NULL; } } _ltng_arena_len=base; }\n");
    fprintf(out, "static void _ltng_arena_cleanup(void){ for(int i=0;i<_ltng_arena_len;i++){ if(_ltng_arena[i]){ char *_ap=_ltng_arena[i]; for(int j=0;j<_ltng_locals_len;j++){ if(_ltng_locals[j]==_ap) _ltng_locals[j]=NULL; } for(int k=i+1;k<_ltng_arena_len;k++){ if(_ltng_arena[k]==_ap) _ltng_arena[k]=NULL; } _ltng_elem_release(_ap); free(_ap); _ltng_arena[i]=NULL; } } _ltng_arena_len=0; free(_ltng_arena); _ltng_arena=NULL; _ltng_arena_cap=0; free(_ltng_arena_frames); _ltng_arena_frames=NULL; _ltng_arena_fdepth=0; _ltng_arena_fcap=0; for(int i=0;i<_ltng_vstrs_len;i++){ if(_ltng_vstrs[i]){ _ltng_elem_release(_ltng_vstrs[i]); } } for(int i=0;i<_ltng_vstrs_len;i++){ if(_ltng_vstrs[i]){ free(_ltng_vstrs[i]); _ltng_vstrs[i]=NULL; } } _ltng_vstrs_len=0; free(_ltng_vstrs); _ltng_vstrs=NULL; _ltng_vstrs_cap=0; }\n");
    fprintf(out, "static void _ltng_frame_push(void){ _ltng_arena_push_frame(); _ltng_locals_push_frame(); _ltng_cap_push_frame(); _ltng_at_push_frame(); _ltng_roots_push_frame(); }\n");
    fprintf(out, "static char *_ltng_arena_dsnew(const char *s){ return _ltng_arena_push(_ltng_ds_new(s?s:\"\")); }\n");
    fprintf(out, "static char *_ltng_arena_dsfmt(const char *fmt,...){ va_list ap; va_start(ap,fmt); char *p=_ltng_ds_vfmt(fmt,ap); va_end(ap); return _ltng_arena_push(p); }\n");
    fprintf(out, "static char *_ltng_concat(char *buf, size_t sz, int n, ...) { (void)buf; (void)sz; va_list ap; va_start(ap,n); size_t total=1; va_list ap2; va_copy(ap2,ap); for(int i=0;i<n;i++){ const char *s=va_arg(ap2,const char*); if(s) total+=strlen(s); } va_end(ap2); char *p=(char*)malloc(total); if(!p){ va_end(ap); return \"\"; } p[0]=0; for(int i=0;i<n;i++){ const char *s=va_arg(ap,const char*); if(s) strcat(p,s); } va_end(ap); return _ltng_arena_push(p); }\n");
    fprintf(out, "static char *_ltng_concat_dyn(int n, ...) { va_list ap; va_start(ap,n); size_t total=1; va_list ap2; va_copy(ap2,ap); for(int i=0;i<n;i++){ const char *s=va_arg(ap2,const char*); if(s) total+=strlen(s); } va_end(ap2); char *p=(char*)malloc(total); if(!p){ va_end(ap); return \"\"; } p[0]=0; for(int i=0;i<n;i++){ const char *s=va_arg(ap,const char*); if(s) strcat(p,s); } va_end(ap); return _ltng_arena_push(p); }\n");
    fprintf(out, "static char *_ltng_repeat(char *buf, size_t sz, const char *s, long long n) { (void)buf; (void)sz; if(!s) s=\"\"; if(n<0) n=0; size_t sl=strlen(s); size_t total=(size_t)n*sl+1; char *p=(char*)malloc(total); if(!p) return \"\"; for(long long i=0;i<n;i++){ memcpy(p + (size_t)i*sl, s, sl); } p[(size_t)n*sl]=0; return _ltng_arena_push(p); }\n");
    fprintf(out, "static char *_ltng_repeat_dyn(const char *s, long long n) { if(!s) s=\"\"; if(n<0) n=0; size_t sl=strlen(s); size_t total=(size_t)n*sl+1; char *p=(char*)malloc(total); if(!p) return \"\"; for(long long i=0;i<n;i++){ memcpy(p + (size_t)i*sl, s, sl); } p[(size_t)n*sl]=0; return _ltng_arena_push(p); }\n");
    fputs(
        "typedef struct LtngTryFrame {\n"
        "    jmp_buf env;\n"
        "    struct LtngTryFrame *prev;\n"
        "    int stack_depth;\n"
        "    int arena_len;\n"
        "    int arena_fdepth;\n"
        "    int locals_len;\n"
        "    int locals_fdepth;\n"
        "    int cap_len;\n"
        "    int cap_fdepth;\n"
        "    int at_len;\n"
        "    int at_fdepth;\n"
        "    int roots_len;\n"
        "    int roots_fdepth;\n"
        "    int exc_save_depth;\n"
        "} LtngTryFrame;\n"
        "static LtngTryFrame *_ltng_try_top = NULL;\n"
        "static const char **_ltng_fn_name = NULL;\n"
        "static int *_ltng_fn_line = NULL;\n"
        "static int *_ltng_fn_col = NULL;\n"
        "static int _ltng_stack_depth = 0;\n"
        "static int _ltng_stack_cap = 0;\n"
        "static char *_ltng_exc_type = NULL;\n"
        "static char *_ltng_exc_msg = NULL;\n"
        "static char *_ltng_exc_value = NULL;\n"
        "static char *_ltng_exc_trace = NULL;\n"
        "static int _ltng_exc_line = 0;\n"
        "static int _ltng_exc_col = 0;\n"
        "static char *_ltng_exc_func = NULL;\n"
        "static char **_ltng_exc_extra_k=NULL; static char **_ltng_exc_extra_v=NULL; static int _ltng_exc_extra_n=0,_ltng_exc_extra_cap=0;\n"
        "static void _ltng_exc_extra_clear(void){ for(int i=0;i<_ltng_exc_extra_n;i++){ free(_ltng_exc_extra_k[i]); free(_ltng_exc_extra_v[i]); } _ltng_exc_extra_n=0; }\n"
        "static void _ltng_exc_extra_set(const char *k, const char *v){ if(!k||!*k) return; for(int i=0;i<_ltng_exc_extra_n;i++){ if(strcmp(_ltng_exc_extra_k[i],k)==0){ _ltng_ds_set(&_ltng_exc_extra_v[i], v?v:\"\"); return; } } if(_ltng_exc_extra_n>=_ltng_exc_extra_cap){ int nc=_ltng_exc_extra_cap?_ltng_exc_extra_cap*2:8; char **nk=(char**)realloc(_ltng_exc_extra_k,nc*sizeof(char*)); char **nv=(char**)realloc(_ltng_exc_extra_v,nc*sizeof(char*)); if(!nk||!nv) return; _ltng_exc_extra_k=nk; _ltng_exc_extra_v=nv; _ltng_exc_extra_cap=nc; } _ltng_exc_extra_k[_ltng_exc_extra_n]=_ltng_ds_new(k); _ltng_exc_extra_v[_ltng_exc_extra_n]=_ltng_ds_new(v?v:\"\"); _ltng_exc_extra_n++; }\n"
        "static const char *_ltng_exc_extra_get(const char *k){ if(!k) return \"\"; for(int i=0;i<_ltng_exc_extra_n;i++){ if(strcmp(_ltng_exc_extra_k[i],k)==0) return _ltng_exc_extra_v[i]?_ltng_exc_extra_v[i]:\"\"; } return \"\"; }\n"
        "static const char *_ltng_exc_s(const char *s){ return s ? s : \"\"; }\n"
        "static void _ltng_exc_ensure(void){ if(!_ltng_exc_type) _ltng_exc_type=_ltng_ds_new(\"\"); if(!_ltng_exc_msg) _ltng_exc_msg=_ltng_ds_new(\"\"); if(!_ltng_exc_value) _ltng_exc_value=_ltng_ds_new(\"\"); if(!_ltng_exc_trace) _ltng_exc_trace=_ltng_ds_new(\"\"); if(!_ltng_exc_func) _ltng_exc_func=_ltng_ds_new(\"\"); }\n",
        out);
    /* Exception type inheritance helper */
    fprintf(out, "static int _ltng_exc_type_is_a(const char *type, const char *target){\n");
    fprintf(out, "    if(!type) type=\"\"; if(!target) target=\"\";\n");
    fprintf(out, "    if(strcmp(type,target)==0) return 1;\n");
    fprintf(out, "    if(strcmp(target,\"Error\")==0 && type[0]) return 1;\n");
    {
        int n = ltng_exc_type_count();
        for (int i=0;i<n;i++) {
            ExcTypeDef *e = ltng_exc_type_get(i);
            if (!e || !e->name) continue;
            fprintf(out, "    if(strcmp(type,\"%s\")==0){", e->name);
            const char *cur = e->name;
            int depth = 0;
            while (cur && *cur && depth < 32) {
                fprintf(out, " if(strcmp(target,\"%s\")==0) return 1;", cur);
                ExcTypeDef *ce = ltng_exc_type_lookup(cur);
                if (!ce || !ce->parent || !ce->parent[0] || strcmp(ce->parent,cur)==0) break;
                cur = ce->parent; depth++;
            }
            if (cur && strcmp(cur,"Error")!=0) fprintf(out, " if(strcmp(target,\"%s\")==0) return 1;", cur);
            fprintf(out, " return strcmp(target,\"Error\")==0; }\n");
        }
    }
    fprintf(out, "    return 0;\n}\n");
    fputs(
        "typedef struct {\n"
        "    char *type;\n"
        "    char *msg;\n"
        "    char *value;\n"
        "    char *trace;\n"
        "    int line;\n"
        "    int col;\n"
        "    char *func;\n"
        "    char **extra_k;\n"
        "    char **extra_v;\n"
        "    int extra_n;\n"
        "} LtngExcSaved;\n"
        "static void _ltng_exc_saved_init(LtngExcSaved *s){ if(!s) return; s->type=_ltng_ds_new(\"\"); s->msg=_ltng_ds_new(\"\"); s->value=_ltng_ds_new(\"\"); s->trace=_ltng_ds_new(\"\"); s->func=_ltng_ds_new(\"\"); s->line=0; s->col=0; s->extra_k=NULL; s->extra_v=NULL; s->extra_n=0; }\n"
        "static void _ltng_exc_saved_free(LtngExcSaved *s){ if(!s) return; if(s->type) free(s->type); if(s->msg) free(s->msg); if(s->value) free(s->value); if(s->trace) free(s->trace); if(s->func) free(s->func); for(int i=0;i<s->extra_n;i++){ free(s->extra_k[i]); free(s->extra_v[i]); } free(s->extra_k); free(s->extra_v); s->type=s->msg=s->value=s->trace=s->func=NULL; s->extra_k=NULL; s->extra_v=NULL; s->extra_n=0; }\n"
        "static LtngExcSaved **_ltng_exc_save_rt=NULL; static int _ltng_exc_save_rt_len=0,_ltng_exc_save_rt_cap=0;\n"
        "static void _ltng_exc_save_rt_push(LtngExcSaved *s){ if(!s) return; if(_ltng_exc_save_rt_len>=_ltng_exc_save_rt_cap){ int nc=_ltng_exc_save_rt_cap?_ltng_exc_save_rt_cap*2:16; LtngExcSaved **na=(LtngExcSaved**)realloc(_ltng_exc_save_rt,nc*sizeof(LtngExcSaved*)); if(!na) return; _ltng_exc_save_rt=na; _ltng_exc_save_rt_cap=nc; } _ltng_exc_save_rt[_ltng_exc_save_rt_len++]=s; }\n"
        "static void _ltng_exc_save_rt_pop(LtngExcSaved *s){ if(_ltng_exc_save_rt_len>0 && _ltng_exc_save_rt[_ltng_exc_save_rt_len-1]==s){ _ltng_exc_save_rt_len--; return; } for(int i=_ltng_exc_save_rt_len-1;i>=0;i--){ if(_ltng_exc_save_rt[i]==s){ for(int j=i;j<_ltng_exc_save_rt_len-1;j++) _ltng_exc_save_rt[j]=_ltng_exc_save_rt[j+1]; _ltng_exc_save_rt_len--; return; } } }\n"
        "static void _ltng_exc_saves_free_above(int depth){ if(depth<0) depth=0; while(_ltng_exc_save_rt_len>depth){ _ltng_exc_save_rt_len--; _ltng_exc_saved_free(_ltng_exc_save_rt[_ltng_exc_save_rt_len]); } }\n"
        "static void _ltng_fn_push(const char *name, int line, int col) {\n"
        "    if (_ltng_stack_depth >= _ltng_stack_cap) {\n"
        "        int nc = _ltng_stack_cap ? _ltng_stack_cap * 2 : 16;\n"
        "        const char **nn = (const char**)realloc(_ltng_fn_name, sizeof(const char*) * nc);\n"
        "        int *nl = (int*)realloc(_ltng_fn_line, sizeof(int) * nc);\n"
        "        int *nc2 = (int*)realloc(_ltng_fn_col, sizeof(int) * nc);\n"
        "        if (!nn || !nl || !nc2) return;\n"
        "        _ltng_fn_name = nn; _ltng_fn_line = nl; _ltng_fn_col = nc2; _ltng_stack_cap = nc;\n"
        "    }\n"
        "    _ltng_fn_name[_ltng_stack_depth] = name ? name : \"?\";\n"
        "    _ltng_fn_line[_ltng_stack_depth] = line;\n"
        "    _ltng_fn_col[_ltng_stack_depth] = col;\n"
        "    _ltng_stack_depth++;\n"
        "}\n"
        "static void _ltng_fn_pop(void) { if (_ltng_stack_depth > 0) _ltng_stack_depth--; }\n",
        out);
    fputs(
        "static void _ltng_capture_trace(int line, int col) {\n"
        "    _ltng_exc_ensure();\n"
        "    _ltng_exc_line = line;\n"
        "    _ltng_exc_col = col;\n"
        "    _ltng_ds_set(&_ltng_exc_func, \"\");\n"
        "    _ltng_ds_set(&_ltng_exc_trace, \"\");\n"
        "    if (_ltng_stack_depth > 0) {\n"
        "        _ltng_ds_set(&_ltng_exc_func, _ltng_fn_name[_ltng_stack_depth - 1]);\n"
        "        char *ln = _ltng_ds_fmt(\"  at %s (%s:%d:%d)\\n\", _ltng_fn_name[_ltng_stack_depth - 1], _ltng_src_file, line, col);\n"
        "        _ltng_ds_append(&_ltng_exc_trace, ln); free(ln);\n"
        "        for (int i = _ltng_stack_depth - 2; i >= 0; i--) {\n"
        "            ln = _ltng_ds_fmt(\"  at %s (%s:%d:%d)\\n\", _ltng_fn_name[i], _ltng_src_file, _ltng_fn_line[i + 1], _ltng_fn_col[i + 1]);\n"
        "            _ltng_ds_append(&_ltng_exc_trace, ln); free(ln);\n"
        "        }\n"
        "    } else {\n"
        "        char *ln = _ltng_ds_fmt(\"  at <top-level> (%s:%d:%d)\\n\", _ltng_src_file, line, col);\n"
        "        _ltng_ds_append(&_ltng_exc_trace, ln); free(ln);\n"
        "    }\n"
        "}\n"
        "static void _ltng_exc_save_to(LtngExcSaved *s) {\n"
        "    _ltng_exc_ensure();\n"
        "    _ltng_ds_set(&s->type, _ltng_exc_type);\n"
        "    _ltng_ds_set(&s->msg, _ltng_exc_msg);\n"
        "    _ltng_ds_set(&s->value, _ltng_exc_value);\n"
        "    _ltng_ds_set(&s->trace, _ltng_exc_trace);\n"
        "    s->line = _ltng_exc_line; s->col = _ltng_exc_col;\n"
        "    _ltng_ds_set(&s->func, _ltng_exc_func);\n"
        "    for(int i=0;i<s->extra_n;i++){ free(s->extra_k[i]); free(s->extra_v[i]); } free(s->extra_k); free(s->extra_v); s->extra_k=NULL; s->extra_v=NULL; s->extra_n=_ltng_exc_extra_n;\n"
        "    if(s->extra_n>0){ s->extra_k=(char**)malloc(sizeof(char*)*s->extra_n); s->extra_v=(char**)malloc(sizeof(char*)*s->extra_n); for(int i=0;i<s->extra_n;i++){ s->extra_k[i]=_ltng_ds_new(_ltng_exc_extra_k[i]); s->extra_v[i]=_ltng_ds_new(_ltng_exc_extra_v[i]); } }\n"
        "}\n"
        "static void _ltng_exc_restore_from(const LtngExcSaved *s) {\n"
        "    _ltng_exc_ensure();\n"
        "    _ltng_ds_set(&_ltng_exc_type, _ltng_exc_s(s->type));\n"
        "    _ltng_ds_set(&_ltng_exc_msg, _ltng_exc_s(s->msg));\n"
        "    _ltng_ds_set(&_ltng_exc_value, _ltng_exc_s(s->value));\n"
        "    _ltng_ds_set(&_ltng_exc_trace, _ltng_exc_s(s->trace));\n"
        "    _ltng_exc_line = s->line; _ltng_exc_col = s->col;\n"
        "    _ltng_ds_set(&_ltng_exc_func, _ltng_exc_s(s->func));\n"
        "    _ltng_exc_extra_clear(); for(int i=0;i<s->extra_n;i++) _ltng_exc_extra_set(s->extra_k[i], s->extra_v[i]);\n"
        "}\n"
        "static void _ltng_handles_cleanup(void);\n"
        "static void _ltng_uncaught(void) {\n"
        "    _ltng_exc_ensure();\n"
        "    if (_ltng_exc_msg[0]) fprintf(stderr, \"%s: %s\\n\", _ltng_exc_type[0] ? _ltng_exc_type : \"Error\", _ltng_exc_msg);\n"
        "    else fprintf(stderr, \"%s\\n\", _ltng_exc_type[0] ? _ltng_exc_type : \"Error\");\n"
        "    if (_ltng_exc_trace[0]) fputs(_ltng_exc_trace, stderr);\n"
        "    fflush(stderr);\n"
        "    _ltng_cap_cleanup();\n"
        "    _ltng_locals_cleanup();\n"
        "    _ltng_at_cleanup();\n"
        "    _ltng_roots_cleanup();\n"
        "    _ltng_arena_cleanup();\n"
        "    _ltng_handles_cleanup();\n"
        "    exit(1);\n"
        "}\n"
        "static void _ltng_throw_value(const char *type, const char *msg, int line, int col) {\n"
        "    _ltng_exc_ensure();\n"
        "    _ltng_exc_extra_clear();\n"
        "    _ltng_ds_set(&_ltng_exc_type, (type && type[0]) ? type : \"Error\");\n"
        "    _ltng_ds_set(&_ltng_exc_msg, msg ? msg : \"\");\n"
        "    _ltng_ds_set(&_ltng_exc_value, msg ? msg : \"\");\n"
        "    _ltng_capture_trace(line, col);\n"
        "    if (!_ltng_try_top) _ltng_uncaught();\n"
        "    _ltng_exc_saves_free_above(_ltng_try_top->exc_save_depth);\n"
        "    longjmp(_ltng_try_top->env, 1);\n"
        "}\n"
        "static void _ltng_rethrow(void) {\n"
        "    if (!_ltng_try_top) _ltng_uncaught();\n"
        "    _ltng_exc_saves_free_above(_ltng_try_top->exc_save_depth);\n"
        "    longjmp(_ltng_try_top->env, 1);\n"
        "}\n",
        out);
    fprintf(out, "\n");
    /* Dynamic array runtime helpers. Arrays are represented as char **data plus
       int len and int cap. Each element is a strdup'd char buffer. Indexing is
       1-based for positive indices, counts from the end for negative indices,
       and index 0 is invalid (returns ""). All '%' below are escaped for fprintf.
       Functions that may realloc take char ***d so the caller's pointer is updated. */
    fprintf(out, "static char *_ltng_arr_strdup(const char *s){ if(!s) s=\"\"; size_t n=strlen(s)+1; char *p=(char*)malloc(n); if(p) memcpy(p,s,n); return p; }\n");
    fprintf(out, "static char *_ltng_elem_deepcopy(const char *v);\n");
    fprintf(out, "static void _ltng_elem_release(char *s);\n");
    fprintf(out, "static void _ltng_handle_retain(const char *s);\n");
    fprintf(out, "static char *_ltng_elem_dup_retain(const char *v);\n");
    /* Boxed dynamic value (Phase 0 scaffolding). */
    fprintf(out, "typedef enum { LTNG_V_NULL=0, LTNG_V_INT, LTNG_V_FLOAT, LTNG_V_NUM, LTNG_V_BOOL, LTNG_V_STRING, LTNG_V_CHAR, LTNG_V_ARRAY, LTNG_V_OBJECT } LtngVTag;\n");
    fprintf(out, "typedef struct { LtngVTag tag; long long i; double f; char *s; struct _ltng_ah *arr; struct _ltng_objh *obj; } LtngValue;\n");
    fprintf(out, "static LtngValue _ltng_v_null(void){ LtngValue v; memset(&v,0,sizeof(v)); v.tag=LTNG_V_NULL; v.s=NULL; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_int(long long n){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_INT; v.i=n; v.f=(double)n; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_float(double n){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_FLOAT; v.f=n; v.i=(long long)n; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_num(double n){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_NUM; v.f=n; v.i=(long long)n; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_bool(int n){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_BOOL; v.i=n?1:0; v.f=n?1.0:0.0; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_string(const char *s){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_STRING; v.s=_ltng_vstr_push(_ltng_ds_new(s?s:\"\")); if(v.s) _ltng_handle_retain(v.s); v.f=atof(v.s); v.i=(long long)v.f; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_char(const char *s){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_CHAR; v.s=_ltng_vstr_push(_ltng_ds_new(s?s:\"\")); if(v.s) _ltng_handle_retain(v.s); v.f=atof(v.s); v.i=(long long)v.f; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_array(_ltng_ah *a){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_ARRAY; v.arr=a; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_object(_ltng_objh *o){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_OBJECT; v.obj=o; return v; }\n");
    fprintf(out, "static const char *_ltng_v_typeof(LtngValue v){ switch(v.tag){ case LTNG_V_INT: return \"int\"; case LTNG_V_FLOAT: return \"float\"; case LTNG_V_NUM: return \"num\"; case LTNG_V_BOOL: return \"bool\"; case LTNG_V_STRING: return \"string\"; case LTNG_V_CHAR: return \"char\"; case LTNG_V_ARRAY: return \"array\"; case LTNG_V_OBJECT: return \"object\"; default: return \"null\"; } }\n");
    fprintf(out, "static const char *_ltng_v_as_cstr(LtngValue *v){ static char _b2[8][64]; static int _bi2=0; if(!v) return \"\"; if(v->s) return v->s; if(v->tag==LTNG_V_BOOL){ return v->i ? \"true\" : \"false\"; } if(v->tag==LTNG_V_INT){ _bi2=(_bi2+1)%%8; snprintf(_b2[_bi2],64,\"%%lld\",v->i); return _b2[_bi2]; } if(v->tag==LTNG_V_FLOAT||v->tag==LTNG_V_NUM){ _bi2=(_bi2+1)%%8; snprintf(_b2[_bi2],64,\"%%g\",v->f); return _b2[_bi2]; } if(v->tag==LTNG_V_ARRAY && v->arr){ _bi2=(_bi2+1)%%8; snprintf(_b2[_bi2],64,\"__ltng_ah:%%llu\",(unsigned long long)(uintptr_t)v->arr); return _b2[_bi2]; } if(v->tag==LTNG_V_OBJECT && v->obj){ _bi2=(_bi2+1)%%8; snprintf(_b2[_bi2],64,\"__ltng_objh:%%llu\",(unsigned long long)(uintptr_t)v->obj); return _b2[_bi2]; } return \"\"; }\n");
    fprintf(out, "static double _ltng_v_as_num(LtngValue v){ if(v.tag==LTNG_V_INT||v.tag==LTNG_V_BOOL) return (double)v.i; if(v.tag==LTNG_V_FLOAT||v.tag==LTNG_V_NUM) return v.f; return atof(v.s?v.s:\"\"); }\n");
    fprintf(out, "static long long _ltng_v_as_int(LtngValue v){ if(v.tag==LTNG_V_INT||v.tag==LTNG_V_BOOL) return v.i; if(v.tag==LTNG_V_FLOAT||v.tag==LTNG_V_NUM) return (long long)v.f; return (long long)atoll(v.s?v.s:\"\"); }\n");
    fprintf(out, "static int _ltng_v_truthy(LtngValue v){ switch(v.tag){ case LTNG_V_NULL: return 0; case LTNG_V_BOOL: case LTNG_V_INT: return v.i!=0; case LTNG_V_FLOAT: case LTNG_V_NUM: return v.f!=0.0; case LTNG_V_STRING: case LTNG_V_CHAR: return v.s && v.s[0] && strcmp(v.s,\"0\")!=0 && strcmp(v.s,\"false\")!=0; case LTNG_V_ARRAY: return v.arr!=NULL; case LTNG_V_OBJECT: return v.obj!=NULL; } return 0; }\n");
    fprintf(out, "static LtngValue _ltng_v_add(LtngValue a, LtngValue b){ int an=(a.tag==LTNG_V_INT||a.tag==LTNG_V_FLOAT||a.tag==LTNG_V_NUM||a.tag==LTNG_V_BOOL); int bn=(b.tag==LTNG_V_INT||b.tag==LTNG_V_FLOAT||b.tag==LTNG_V_NUM||b.tag==LTNG_V_BOOL); if(an && bn){ double r=_ltng_v_as_num(a)+_ltng_v_as_num(b); if((a.tag==LTNG_V_INT||a.tag==LTNG_V_BOOL) && (b.tag==LTNG_V_INT||b.tag==LTNG_V_BOOL)) return _ltng_v_int((long long)r); return _ltng_v_num(r); } const char *as=_ltng_v_as_cstr(&a); const char *bs=_ltng_v_as_cstr(&b); char *p=_ltng_ds_fmt(\"%%s%%s\",as?as:\"\",bs?bs:\"\"); LtngValue r=_ltng_v_string(p?p:\"\"); if(p) free(p); return r; }\n");
    fprintf(out, "static int _ltng_is_intstr(const char *s){ if(!s||!*s) return 0; if(*s=='-'||*s=='+') s++; if(!*s) return 0; while(*s){ if(*s<'0'||*s>'9') return 0; s++; } return 1; }\n");
    fprintf(out, "static int _ltng_is_numstr(const char *s){ if(!s||!*s) return 0; char *e=NULL; strtod(s,&e); if(e==s) return 0; while(*e && isspace((unsigned char)*e)) e++; return *e==0; }\n");
    fprintf(out, "static const char *_ltng_typeof_dynamic(const char *s){ if(!s) return \"null\"; if(strcmp(s,\"true\")==0||strcmp(s,\"false\")==0) return \"bool\"; if(_ltng_is_numstr(s)) return \"num\"; return \"string\"; }\n");
    fprintf(out, "static LtngValue _ltng_v_numstr(const char *s){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_NUM; v.f=atof(s?s:\"0\"); v.i=(long long)v.f; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_intstr(const char *s){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_INT; v.i=(long long)atoll(s?s:\"0\"); v.f=(double)v.i; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_floatstr(const char *s){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_FLOAT; v.f=atof(s?s:\"0\"); v.i=(long long)v.f; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_boolstr(const char *s){ LtngValue v=_ltng_v_null(); v.tag=LTNG_V_BOOL; v.i=(s && (strcmp(s,\"true\")==0||strcmp(s,\"1\")==0))?1:0; v.f=v.i?1.0:0.0; return v; }\n");
    fprintf(out, "static LtngValue _ltng_v_from_cstr(const char *s){ return _ltng_v_string(s?s:\"\"); }\n");
    fprintf(out, "static LtngValue _ltng_v_from_cstr_dyn(const char *s){ if(!s) return _ltng_v_null(); if(strcmp(s,\"true\")==0||strcmp(s,\"false\")==0) return _ltng_v_boolstr(s); if(_ltng_is_numstr(s)) return _ltng_v_numstr(s); return _ltng_v_string(s); }\n");
    fprintf(out, "static LtngValue _ltng_v_box_ret(const char *s, int type_hint){ /* VarType: INT=0 FLOAT=1 NUM=2 STRING=3 CHAR=4 BOOL=5 OBJECT=6 NULL=7 ARRAY=8 VOID=9 */ if(type_hint==0) return _ltng_v_intstr(s?s:\"\"); if(type_hint==1) return _ltng_v_floatstr(s?s:\"\"); if(type_hint==2) return _ltng_v_numstr(s?s:\"\"); if(type_hint==5) return _ltng_v_boolstr(s?s:\"\"); if(type_hint==3||type_hint==4||type_hint==6||type_hint==9) return _ltng_v_string(s?s:\"\"); /* NULL/unknown dynamic: infer numeric/bool to preserve dynamic num */ return _ltng_v_from_cstr_dyn(s); }\n");
    fprintf(out, "static const char *_ltng_v_cstr(LtngValue v){ static char _b[8][64]; static int _bi=0; if(v.s) return v.s; if(v.tag==LTNG_V_BOOL){ return v.i ? \"true\" : \"false\"; } if(v.tag==LTNG_V_INT){ _bi=(_bi+1)%%8; snprintf(_b[_bi],64,\"%%lld\",v.i); return _b[_bi]; } if(v.tag==LTNG_V_FLOAT||v.tag==LTNG_V_NUM){ _bi=(_bi+1)%%8; snprintf(_b[_bi],64,\"%%g\",v.f); return _b[_bi]; } if(v.tag==LTNG_V_ARRAY && v.arr){ _bi=(_bi+1)%%8; snprintf(_b[_bi],64,\"__ltng_ah:%%llu\",(unsigned long long)(uintptr_t)v.arr); return _b[_bi]; } if(v.tag==LTNG_V_OBJECT && v.obj){ _bi=(_bi+1)%%8; snprintf(_b[_bi],64,\"__ltng_objh:%%llu\",(unsigned long long)(uintptr_t)v.obj); return _b[_bi]; } return \"\"; }\n");
    fprintf(out, "static LtngValue *_ltng_arr_new(int cap){ if(cap<1)cap=1; LtngValue *d=(LtngValue*)malloc(sizeof(LtngValue)*cap); for(int i=0;i<cap;i++) d[i]=_ltng_v_null(); return d; }\n");
    fprintf(out, "static void _ltng_arr_ensure(LtngValue **d,int *len,int *cap,int need){ if(*cap>=need) return; int nc=*cap?*cap*2:1; while(nc<need) nc*=2; LtngValue *nd=(LtngValue*)realloc(*d,sizeof(LtngValue)*nc); if(!nd) return; *d=nd; for(int i=*cap;i<nc;i++) (*d)[i]=_ltng_v_null(); *cap=nc; }\n");
    fprintf(out, "static void _ltng_arr_release_v(LtngValue v){ const char *s=_ltng_v_cstr(v); if(s && (strncmp(s,\"__ltng_ah:\",10)==0||strncmp(s,\"__ltng_objh:\",12)==0)) _ltng_elem_release((char*)s); }\n");
    fprintf(out, "static LtngValue _ltng_arr_retain_v(LtngValue v){ const char *s=_ltng_v_cstr(v); if(s && (strncmp(s,\"__ltng_ah:\",10)==0||strncmp(s,\"__ltng_objh:\",12)==0)) _ltng_handle_retain(s); return v; }\n");
    fprintf(out, "static void _ltng_arr_set_elem(LtngValue *d,int idx,LtngValue v){ _ltng_arr_release_v(d[idx]); d[idx]=v; }\n");
    fprintf(out, "static void _ltng_arr_set_elem_s(LtngValue *d,int idx,const char *v){ LtngValue _nv=_ltng_v_from_cstr_dyn(v?v:\"\"); _ltng_arr_retain_v(_nv); _ltng_arr_set_elem(d,idx,_nv); }\n");
    fprintf(out, "static _ltng_ah *_ltng_v_ah(LtngValue v){ if(v.arr) return v.arr; if(v.s){ _ltng_ah *h=_ltng_ah_unbox(v.s); if(h) return h; } return NULL; }\n");
    fprintf(out, "static const char *_ltng_v_typeof_s(LtngValue v){ return _ltng_v_typeof(v); }\n");
    fprintf(out, "static const char *_ltng_arr_get(LtngValue *d,int len,int idx){ if(idx>=0&&idx<len) return _ltng_v_cstr(d[idx]); if(idx<0&&len+idx>=0) return _ltng_v_cstr(d[len+idx]); return \"\"; }\n");
    fprintf(out, "static __attribute__((unused)) LtngValue _ltng_arr_getv(LtngValue *d,int len,int idx){ if(idx>=0&&idx<len) return d[idx]; if(idx<0&&len+idx>=0) return d[len+idx]; return _ltng_v_null(); }\n");
    fprintf(out, "static void _ltng_arr_set(LtngValue *d,int *len,int *cap,int idx,const char *v){ (void)cap; if(idx<0||idx>=*len) return; _ltng_arr_set_elem_s(d,idx,v); }\n");
    fprintf(out, "static __attribute__((unused)) void _ltng_arr_setv(LtngValue *d,int *len,int *cap,int idx,LtngValue v){ (void)cap; if(idx<0||idx>=*len) return; _ltng_arr_retain_v(v); _ltng_arr_set_elem(d,idx,v); }\n");
    fprintf(out, "static void _ltng_arr_push(LtngValue **d,int *len,int *cap,const char *v){ _ltng_arr_ensure(d,len,cap,*len+1); LtngValue _nv=_ltng_v_from_cstr_dyn(v?v:\"\"); _ltng_arr_retain_v(_nv); (*d)[*len]=_nv; (*len)++; }\n");
    fprintf(out, "static __attribute__((unused)) void _ltng_arr_pushv(LtngValue **d,int *len,int *cap,LtngValue v){ _ltng_arr_ensure(d,len,cap,*len+1); _ltng_arr_retain_v(v); (*d)[*len]=v; (*len)++; }\n");
    fprintf(out, "static char *_ltng_arr_pop(LtngValue *d,int *len){ if(*len<=0){ return _ltng_arena_push(_ltng_ds_new(\"\")); } (*len)--; LtngValue v=d[*len]; d[*len]=_ltng_v_null(); char *s=_ltng_ds_new(_ltng_v_cstr(v)); _ltng_arr_release_v(v); return _ltng_arena_push(s); }\n");
    fprintf(out, "static char *_ltng_arr_pop_index(LtngValue *d,int *len,int idx){ /* idx is 1-based positive, negative from end, 0 invalid */ if(idx==0) _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); if(idx>0) idx=idx-1; else if(idx<0) idx=*len+idx; if(idx<0||idx>=*len){ return _ltng_arena_push(_ltng_ds_new(\"\")); } char *s=_ltng_ds_new(_ltng_v_cstr(d[idx])); _ltng_arr_release_v(d[idx]); for(int j=idx;j<*len-1;j++) d[j]=d[j+1]; d[*len-1]=_ltng_v_null(); (*len)--; return _ltng_arena_push(s); }\n");
    fprintf(out, "static void _ltng_arr_insert(LtngValue **d,int *len,int *cap,int idx,const char *v){ /* idx 1-based */ if(idx==0) _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); if(idx>0) idx=idx-1; else if(idx<0) idx=*len+idx; if(idx<0) idx=0; if(idx>*len) idx=*len; _ltng_arr_ensure(d,len,cap,*len+1); for(int j=*len;j>idx;j--) (*d)[j]=(*d)[j-1]; (*d)[idx]=_ltng_v_from_cstr_dyn(v?v:\"\"); _ltng_arr_retain_v((*d)[idx]); (*len)++; }\n");
    fprintf(out, "static __attribute__((unused)) void _ltng_arr_insertv(LtngValue **d,int *len,int *cap,int idx,LtngValue v){ /* idx 1-based */ if(idx==0) _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); if(idx>0) idx=idx-1; else if(idx<0) idx=*len+idx; if(idx<0) idx=0; if(idx>*len) idx=*len; _ltng_arr_ensure(d,len,cap,*len+1); for(int j=*len;j>idx;j--) (*d)[j]=(*d)[j-1]; (*d)[idx]=v; _ltng_arr_retain_v((*d)[idx]); (*len)++; }\n");
    fprintf(out, "static char *_ltng_arr_remove(LtngValue *d,int *len,int idx){ /* idx is 1-based positive, negative from end, 0 invalid */ if(idx==0) _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); if(idx>0) idx=idx-1; else if(idx<0) idx=*len+idx; if(idx<0||idx>=*len) return _ltng_arena_push(_ltng_ds_new(\"\")); char *s=_ltng_ds_new(_ltng_v_cstr(d[idx])); _ltng_arr_release_v(d[idx]); for(int j=idx;j<*len-1;j++) d[j]=d[j+1]; d[*len-1]=_ltng_v_null(); (*len)--; return _ltng_arena_push(s); }\n");
    fprintf(out, "static int _ltng_arr_contains(LtngValue *d,int len,const char *v){ for(int i=0;i<len;i++){ const char *s=_ltng_v_cstr(d[i]); if(s&&strcmp(s,v)==0) return 1; } return 0; }\n");
    fprintf(out, "static int _ltng_arr_indexof(LtngValue *d,int len,const char *v){ for(int i=0;i<len;i++){ const char *s=_ltng_v_cstr(d[i]); if(s&&strcmp(s,v)==0) return i+1; } return 0; }\n");
    fprintf(out, "static void _ltng_arr_reverse(LtngValue *d,int len){ for(int i=0,j=len-1;i<j;i++,j--){ LtngValue t=d[i]; d[i]=d[j]; d[j]=t; } }\n");
    fprintf(out, "static int _ltng_arr_numcmp(const char *a,const char *b){ char *ea=NULL,*eb=NULL; double da=strtod(a?a:\"\",&ea); double db=strtod(b?b:\"\",&eb); int na=(ea&&*ea==0&&a&&*a); int nb=(eb&&*eb==0&&b&&*b); if(na&&nb){ if(da<db) return -1; if(da>db) return 1; return 0; } return strcmp(a?a:\"\", b?b:\"\"); }\n");
    fprintf(out, "static int _ltng_arr_cmp(const void *a,const void *b){ const LtngValue *va=(const LtngValue*)a; const LtngValue *vb=(const LtngValue*)b; return _ltng_arr_numcmp(_ltng_v_cstr(*va), _ltng_v_cstr(*vb)); }\n");
    fprintf(out, "static void _ltng_arr_sort(LtngValue *d,int len){ qsort(d,(size_t)len,sizeof(LtngValue),_ltng_arr_cmp); }\n");
    fprintf(out, "static void _ltng_arr_copy(LtngValue *sd,LtngValue **dd,int *dl,int *dc,int sl){ _ltng_arr_ensure(dd,dl,dc,sl); for(int i=sl;i<*dl;i++){ _ltng_arr_release_v((*dd)[i]); (*dd)[i]=_ltng_v_null(); } for(int i=0;i<sl;i++){ _ltng_arr_release_v((*dd)[i]); (*dd)[i]=sd[i]; _ltng_arr_retain_v((*dd)[i]); } *dl=sl; }\n");
    fprintf(out, "static void _ltng_arr_slice(LtngValue *sd,int sl,int start,int end,LtngValue **dd,int *dl,int *dc){ if(start==0||end==0) _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); if(start>0) start=start-1; else if(start<0) start=sl+start; if(end>0) end=end-1; else if(end<0) end=sl+end; if(start<0) start=0; if(end<0) end=0; if(end>sl) end=sl; if(start>sl) start=sl; if(start>end) start=end; int n=end-start; _ltng_arr_ensure(dd,dl,dc,n); for(int i=0;i<*dl;i++){ _ltng_arr_release_v((*dd)[i]); (*dd)[i]=_ltng_v_null(); } *dl=0; for(int i=0;i<n;i++){ _ltng_arr_ensure(dd,dl,dc,*dl+1); (*dd)[*dl]=sd[start+i]; _ltng_arr_retain_v((*dd)[*dl]); (*dl)++; } }\n");
    fprintf(out, "static void _ltng_arr_free(LtngValue *d,int len){ if(!d) return; for(int i=0;i<len;i++){ _ltng_arr_release_v(d[i]); } free(d); }\n");
    fprintf(out, "static void _ltng_arr_clear(LtngValue *d,int *len){ if(!d||!len) return; for(int i=0;i<*len;i++){ _ltng_arr_release_v(d[i]); d[i]=_ltng_v_null(); } *len=0; }\n");
    fprintf(out, "static void _ltng_arr_writeback_ah(LtngValue *d,int idx,_ltng_ah *lah){ if(!d||idx<0||!lah) return; const char *old=_ltng_v_cstr(d[idx]); char *nb=_ltng_ds_fmt(\"__ltng_ah:%%llu\",(unsigned long long)(uintptr_t)lah); if(_ltng_ah_unbox(old)==lah){ d[idx]=_ltng_v_from_cstr_dyn(nb); free(nb); } else { _ltng_arr_set_elem_s(d,idx,nb); free(nb); } }\n");
    fprintf(out, "static int _ltng_idx2(int i0, int i1, int d1) { return i0 * d1 + i1; }\n");
    fprintf(out, "static int _ltng_idx3(int i0, int i1, int i2, int d1, int d2) { return (i0 * d1 + i1) * d2 + i2; }\n");
    fprintf(out, "static char *_ltng_retbuf(void){ return _ltng_arena_dsnew(\"\"); }\n");
    fprintf(out, "static char *_ltng_retbuf_fmt(const char *fmt, ...){ va_list ap; va_start(ap,fmt); char *p=_ltng_ds_vfmt(fmt,ap); va_end(ap); return _ltng_arena_push(p); }\n");
    fprintf(out, "static char *_ltng_ad(double v){ char *p=NULL; _ltng_ds_setfmt(&p,\"%%g\",v); return _ltng_arena_push(p); }\n");
    fprintf(out, "static char *_ltng_as(const char *s){ return _ltng_arena_push(_ltng_ds_new(s?s:\"\")); }\n");
    fprintf(out, "static char *_ltng_from_int(char *buf, long long v){ (void)buf; char *p=NULL; _ltng_ds_setfmt(&p,\"%%lld\",v); return _ltng_arena_push(p); }\n");
    fprintf(out, "static char *_ltng_from_double(char *buf, double v){ (void)buf; char *p=NULL; _ltng_ds_setfmt(&p,\"%%g\",v); return _ltng_arena_push(p); }\n");
    fprintf(out, "static int _ltng_is_num_str(const char *s){ if(!s||!*s) return 0; const char *p=s; if(*p=='-'||*p=='+') p++; int h=0,dot=0; for(;*p;p++){ if(isdigit((unsigned char)*p)) h=1; else if(*p=='.' && !dot){ dot=1; } else return 0; } return h; }\n");
    fprintf(out, "static int _ltng_str_truthy(const char *s){ if(!s) return 0; while(*s==' '||*s=='\\t'||*s=='\\n'||*s=='\\r') s++; if(!*s) return 0; size_t _n=strlen(s); while(_n>0 && (s[_n-1]==' '||s[_n-1]=='\\t'||s[_n-1]=='\\n'||s[_n-1]=='\\r')) _n--; char *t=(char*)malloc(_n+1); if(!t) return 1; for(size_t _i=0;_i<_n;_i++){ char c=s[_i]; if(c>='A'&&c<='Z') c=(char)(c-'A'+'a'); t[_i]=c; } t[_n]=0; int _f=(strcmp(t,\"0\")==0||strcmp(t,\"false\")==0||strcmp(t,\"f\")==0); free(t); return _f?0:1; }\n");
    fprintf(out, "static const char *_ltng_trim_ws(const char *s){ if(!s) return \"\"; while(*s==' '||*s=='\\t'||*s=='\\n'||*s=='\\r') s++; return s; }\n");
    fprintf(out, "static int _ltng_is_valid_numstr(const char *s, int allow_float){ if(!s||!*s) return 0; const char *p=s; if(*p=='+'||*p=='-') p++; int digits=0,dot=0; for(;*p;p++){ if(isdigit((unsigned char)*p)) digits=1; else if(*p=='.' && allow_float && !dot) dot=1; else if(*p==' '||*p=='\\t'||*p=='\\n'||*p=='\\r'){ /* allow trailing ws */ for(;*p;p++){ if(*p!=' '&&*p!='\\t'&&*p!='\\n'&&*p!='\\r') return 0; } break; } else return 0; } return digits; }\n");
    fprintf(out, "static int _ltng_is_boolstr(const char *s){ if(!s) return 0; const char *e=s+strlen(s); while(e>s && (e[-1]==' '||e[-1]=='\\t'||e[-1]=='\\n'||e[-1]=='\\r')) e--; size_t n=(size_t)(e-s); return (n==4&&strncmp(s,\"true\",4)==0)||(n==5&&strncmp(s,\"false\",5)==0)||(n==1&&(*s=='t'||*s=='f')); }\n");
    fprintf(out, "static long long _ltng_strict_toint(const char *s, int line, int col){ const char *t=_ltng_trim_ws(s?s:\"\"); if(_ltng_is_boolstr(t)) { char c=*t; return (c=='t')?1:0; } if(!_ltng_is_valid_numstr(t,1)){ char m[320]; snprintf(m,sizeof(m),\"cannot convert \\\"%%.200s\\\" to int\", s?s:\"\"); _ltng_throw_value(\"ValueError\", m, line, col); } return (long long)atoll(t); }\n");
    fprintf(out, "static double _ltng_strict_tofloat(const char *s, int line, int col){ const char *t=_ltng_trim_ws(s?s:\"\"); if(_ltng_is_boolstr(t)) { char c=*t; return (c=='t')?1.0:0.0; } if(!_ltng_is_valid_numstr(t,1)){ char m[320]; snprintf(m,sizeof(m),\"cannot convert \\\"%%.200s\\\" to float\", s?s:\"\"); _ltng_throw_value(\"ValueError\", m, line, col); } return atof(t); }\n");
    fprintf(out, "static char *_ltng_strict_tochar(const char *s, int line, int col){ const char *t=_ltng_trim_ws(s?s:\"\"); char *p=NULL; if(_ltng_is_valid_numstr(t,0)){ int cv=(int)atoll(t); char tmp[2]={(char)cv,0}; _ltng_ds_set(&p,tmp); return _ltng_arena_push(p); } if(!t[0]){ _ltng_throw_value(\"ValueError\", \"cannot convert empty string to char\", line, col); } char tmp[2]={t[0],0}; _ltng_ds_set(&p,tmp); return _ltng_arena_push(p); }\n");
    fprintf(out, "static char *_ltng_add_sn(const char *a, const char *b){ char *p=NULL; if(_ltng_is_num_str(a)&&_ltng_is_num_str(b)){ double na=atof(a?a:\"0\"),nb=atof(b?b:\"0\"); _ltng_ds_setfmt(&p,\"%%g\",na+nb); } else { _ltng_ds_setfmt(&p,\"%%s%%s\",a?a:\"\",b?b:\"\"); } return _ltng_arena_push(p); }\n");
    fprintf(out, "static long long _ltng_div0_ll(int line, int col){ _ltng_throw_value(\"DivisionError\", \"Division by zero\", line, col); return 0; }\n");
    fprintf(out, "static long long _ltng_mod0_ll(int line, int col){ _ltng_throw_value(\"DivisionError\", \"Modulo by zero\", line, col); return 0; }\n");
    fprintf(out, "static double _ltng_div0_d(int line, int col){ _ltng_throw_value(\"DivisionError\", \"Division by zero\", line, col); return 0.0; }\n");
    fprintf(out, "static double _ltng_mod0_d(int line, int col){ _ltng_throw_value(\"DivisionError\", \"Modulo by zero\", line, col); return 0.0; }\n");
    fprintf(out, "#define _LTNG_DIV_LL(A,B,L,C) ({ long long _b=(long long)(B); _b==0?_ltng_div0_ll((L),(C)):((long long)(A)/_b); })\n");
    fprintf(out, "#define _LTNG_MOD_LL(A,B,L,C) ({ long long _b=(long long)(B); _b==0?_ltng_mod0_ll((L),(C)):((long long)(A)%%_b); })\n");
    fprintf(out, "#define _LTNG_DIV_D(A,B,L,C) ({ double _b=(double)(B); _b==0.0?_ltng_div0_d((L),(C)):((double)(A)/_b); })\n");
    fprintf(out, "#define _LTNG_FMOD_D(A,B,L,C) ({ double _b=(double)(B); _b==0.0?_ltng_mod0_d((L),(C)):fmod((double)(A),_b); })\n");
    fprintf(out, "#define _LTNG_NZDIV_LL(V,L,C) ({ long long _v=(long long)(V); _v==0?_ltng_div0_ll((L),(C)):_v; })\n");
    fprintf(out, "#define _LTNG_NZMOD_LL(V,L,C) ({ long long _v=(long long)(V); _v==0?_ltng_mod0_ll((L),(C)):_v; })\n");
    fprintf(out, "#define _LTNG_NZDIV_D(V,L,C) ({ double _v=(double)(V); _v==0.0?_ltng_div0_d((L),(C)):_v; })\n");
    fprintf(out, "#define _LTNG_NZMOD_D(V,L,C) ({ double _v=(double)(V); _v==0.0?_ltng_mod0_d((L),(C)):_v; })\n");
    fprintf(out, "static char *_ltng_ptr_to_str(void *p){ char *_r=_ltng_ds_fmt(\"%%llu\",(unsigned long long)(uintptr_t)p); return _ltng_arena_push(_r); }\n");
    fprintf(out, "static void *_ltng_str_to_ptr(const char *s){ if(!s||!*s) return NULL; return (void*)(uintptr_t)strtoull(s, NULL, 10); }\n");
    fprintf(out, "typedef enum { LTNG_HEAP_AH=1, LTNG_HEAP_OBJH=2 } LtngHeapKind;\n");
    fprintf(out, "typedef struct LtngHeapObj { unsigned int magic; unsigned char kind; unsigned char mark; unsigned short flags; int rc; struct LtngHeapObj *next; } LtngHeapObj;\n");
    fprintf(out, "typedef struct _ltng_ah { LtngHeapObj hdr; LtngValue *d; int len; int cap; } _ltng_ah;\n");
    fprintf(out, "typedef struct _ltng_objh { LtngHeapObj hdr; int n,cap; char **k; LtngValue *v; } _ltng_objh;\n");
    fprintf(out, "static LtngHeapObj *_ltng_heap_live=NULL; static int _ltng_ah_live_n=0,_ltng_objh_live_n=0;\n");
    fprintf(out, "static void _ltng_heap_live_add(LtngHeapObj *o){ if(!o) return; o->next=_ltng_heap_live; _ltng_heap_live=o; if(o->kind==(unsigned char)LTNG_HEAP_AH) _ltng_ah_live_n++; else if(o->kind==(unsigned char)LTNG_HEAP_OBJH) _ltng_objh_live_n++; }\n");
    fprintf(out, "static int _ltng_heap_is_live(LtngHeapObj *o){ for(LtngHeapObj *p=_ltng_heap_live;p;p=p->next) if(p==o) return 1; return 0; }\n");
    fprintf(out, "static void _ltng_heap_live_rm(LtngHeapObj *o){ LtngHeapObj *prev=NULL; for(LtngHeapObj *p=_ltng_heap_live;p;prev=p,p=p->next){ if(p==o){ if(prev) prev->next=p->next; else _ltng_heap_live=p->next; if(o->kind==(unsigned char)LTNG_HEAP_AH && _ltng_ah_live_n>0) _ltng_ah_live_n--; else if(o->kind==(unsigned char)LTNG_HEAP_OBJH && _ltng_objh_live_n>0) _ltng_objh_live_n--; o->next=NULL; return; } } }\n");
    fprintf(out, "static int _ltng_ah_is_live(_ltng_ah *h){ return h && _ltng_heap_is_live((LtngHeapObj*)h); }\n");
    fprintf(out, "static int _ltng_objh_is_live(_ltng_objh *o){ return o && _ltng_heap_is_live((LtngHeapObj*)o); }\n");
    fprintf(out, "static _ltng_ah *_ltng_ah_new(int cap){ _ltng_ah *h=(_ltng_ah*)malloc(sizeof(_ltng_ah)); if(!h) return NULL; h->d=NULL; h->len=0; h->cap=0; h->hdr.rc=1; h->hdr.magic=0xA11C0DE; h->hdr.mark=0; h->hdr.kind=(unsigned char)LTNG_HEAP_AH; h->hdr.flags=0; h->hdr.next=NULL; if(cap>0) _ltng_arr_ensure(&h->d,&h->len,&h->cap,cap); h->len=0; _ltng_heap_live_add((LtngHeapObj*)h); return h; }\n");
    fprintf(out, "static _ltng_ah *_ltng_ah_new_copy(LtngValue *d, int len, int cap){ _ltng_ah *h=(_ltng_ah*)malloc(sizeof(_ltng_ah)); if(!h) return NULL; h->d=NULL; h->len=0; h->cap=0; h->hdr.rc=1; h->hdr.magic=0xA11C0DE; h->hdr.mark=0; h->hdr.kind=(unsigned char)LTNG_HEAP_AH; h->hdr.flags=0; h->hdr.next=NULL; _ltng_arr_copy(d,&h->d,&h->len,&h->cap,len); _ltng_heap_live_add((LtngHeapObj*)h); return h; }\n");
    fprintf(out, "static char *_ltng_ah_box(_ltng_ah *h){ char *_r=_ltng_ds_fmt(\"__ltng_ah:%%llu\",(unsigned long long)(uintptr_t)h); return _ltng_arena_push(_r); }\n");
    fprintf(out, "static _ltng_ah *_ltng_ah_unbox(const char *s){ if(!s||!*s) return NULL; if(strncmp(s,\"__ltng_ah:\",10)==0){ _ltng_ah *h=(_ltng_ah*)(uintptr_t)strtoull(s+10,NULL,10); if(h && _ltng_ah_is_live(h) && h->hdr.magic==0xA11C0DE && h->hdr.kind==(unsigned char)LTNG_HEAP_AH) return h; return NULL; } return NULL; }\n");
    fprintf(out, "static char *_ltng_ah_pack(LtngValue *d, int len, int cap){ _ltng_ah *h=_ltng_ah_new_copy(d,len,cap); return _ltng_ah_box(h); }\n");
    fprintf(out, "static _ltng_ah *_ltng_ah_unpack(const char *s){ return _ltng_ah_unbox(s); }\n");
    fprintf(out, "static _ltng_ah *_ltng_ah_retain(_ltng_ah *h){ if(h && h->hdr.magic==0xA11C0DE) h->hdr.rc++; return h; }\n");
    fprintf(out, "static void _ltng_ah_release(_ltng_ah *h){ if(!h || !_ltng_ah_is_live(h)) return; if(h->hdr.rc>0) h->hdr.rc--; if(h->hdr.rc<=0){ int _tr=0; for(int _i=0;_i<_ltng_at_len;_i++){ if(_ltng_at[_i].h==h){ _tr=1; break; } } if(_tr) return; h->hdr.magic=0xDEAD; _ltng_heap_live_rm((LtngHeapObj*)h); _ltng_arr_free(h->d,h->len); free(h); } }\n");
    fprintf(out, "static void _ltng_ah_free(_ltng_ah *h){ _ltng_ah_release(h); }\n");
    fprintf(out, "static char *_ltng_ah_to_str(_ltng_ah *h){ char *r=_ltng_ds_new(\"\"); if(h){ for(int i=0;i<h->len;i++){ if(i) _ltng_ds_append(&r,\", \"); _ltng_ds_append(&r,_ltng_v_cstr(h->d[i])); } } return _ltng_arena_push(r); }\n");
    fprintf(out, "static _ltng_objh *_ltng_objh_new(int cap){ if(cap<4) cap=4; _ltng_objh *o=(_ltng_objh*)malloc(sizeof(_ltng_objh)); if(!o) return NULL; o->k=(char**)malloc(sizeof(char*)*cap); o->v=(LtngValue*)malloc(sizeof(LtngValue)*cap); if(!o->k||!o->v){ free(o->k); free(o->v); free(o); return NULL; } for(int i=0;i<cap;i++) o->v[i]=_ltng_v_null(); o->n=0; o->cap=cap; o->hdr.rc=1; o->hdr.magic=0x0B1EC7; o->hdr.mark=0; o->hdr.kind=(unsigned char)LTNG_HEAP_OBJH; o->hdr.flags=0; o->hdr.next=NULL; _ltng_heap_live_add((LtngHeapObj*)o); return o; }\n");
    fprintf(out, "static _ltng_objh *_ltng_objh_retain(_ltng_objh *o){ if(o && o->hdr.magic==0x0B1EC7) o->hdr.rc++; return o; }\n");
    fprintf(out, "static void _ltng_objh_release(_ltng_objh *o){ if(!o || !_ltng_objh_is_live(o)) return; if(o->hdr.rc>0) o->hdr.rc--; if(o->hdr.rc<=0){ o->hdr.magic=0xDEAD; _ltng_heap_live_rm((LtngHeapObj*)o); for(int i=0;i<o->n;i++){ free(o->k[i]); _ltng_arr_release_v(o->v[i]); } free(o->k); free(o->v); free(o); } }\n");
    fprintf(out, "static void _ltng_objh_free(_ltng_objh *o){ _ltng_objh_release(o); }\n");
    fprintf(out, "static _ltng_objh *_ltng_objh_unbox(const char *s){ if(!s||!*s) return NULL; if(strncmp(s,\"__ltng_objh:\",12)==0){ _ltng_objh *o=(_ltng_objh*)(uintptr_t)strtoull(s+12,NULL,10); if(o && _ltng_objh_is_live(o) && o->hdr.magic==0x0B1EC7 && o->hdr.kind==(unsigned char)LTNG_HEAP_OBJH) return o; return NULL; } return NULL; }\n");
    fprintf(out, "static char *_ltng_objh_box(_ltng_objh *o){ char *_r=_ltng_ds_fmt(\"__ltng_objh:%%llu\",(unsigned long long)(uintptr_t)o); return _ltng_arena_push(_r); }\n");
    fprintf(out, "static void _ltng_objh_setv(_ltng_objh *o, const char *k, LtngValue v){ if(!o||!k) return; for(int i=0;i<o->n;i++){ if(strcmp(o->k[i],k)==0){ _ltng_arr_release_v(o->v[i]); o->v[i]=v; _ltng_arr_retain_v(o->v[i]); return; } } if(o->n>=o->cap){ int nc=o->cap*2; if(nc<4) nc=4; char **nk=(char**)realloc(o->k,sizeof(char*)*nc); if(!nk) return; o->k=nk; LtngValue *nv=(LtngValue*)realloc(o->v,sizeof(LtngValue)*nc); if(!nv) return; o->v=nv; for(int j=o->cap;j<nc;j++) o->v[j]=_ltng_v_null(); o->cap=nc; } char *_nk2=_ltng_ds_new(k); if(!_nk2) return; o->k[o->n]=_nk2; o->v[o->n]=v; _ltng_arr_retain_v(o->v[o->n]); o->n++; }\n");
    fprintf(out, "static void _ltng_objh_set(_ltng_objh *o, const char *k, const char *v){ _ltng_objh_setv(o,k,_ltng_v_from_cstr_dyn(v?v:\"\")); }\n");
    fprintf(out, "static LtngValue _ltng_objh_getv(_ltng_objh *o, const char *k){ if(!o||!k) return _ltng_v_null(); for(int i=0;i<o->n;i++){ if(strcmp(o->k[i],k)==0) return o->v[i]; } return _ltng_v_null(); }\n");
    fprintf(out, "static const char *_ltng_objh_get(_ltng_objh *o, const char *k){ if(!o||!k) return \"\"; for(int i=0;i<o->n;i++){ if(strcmp(o->k[i],k)==0) return _ltng_v_cstr(o->v[i]); } return \"\"; }\n");
    fprintf(out, "static _ltng_objh *_ltng_objh_copy(_ltng_objh *o){ if(!o) return NULL; _ltng_objh *n=_ltng_objh_new(o->n); if(!n) return NULL; for(int i=0;i<o->n;i++){ const char *_sv=_ltng_v_cstr(o->v[i]); _ltng_objh *_ov=_ltng_objh_unbox(_sv); _ltng_ah *_av=_ltng_ah_unbox(_sv); if(_ov||_av){ char *_cv=_ltng_elem_deepcopy(_sv); _ltng_objh_set(n,o->k[i],_cv); free(_cv); } else { LtngValue _vv=o->v[i]; if(_vv.s) _vv.s=_ltng_vstr_push(_ltng_ds_new(_vv.s)); _ltng_objh_setv(n,o->k[i],_vv); } } return n; }\n");
    fprintf(out, "static char *_ltng_objh_get_str(const char *s, const char *k){ _ltng_objh *o=_ltng_objh_unbox(s); if(!o) return \"\"; return (char*)_ltng_objh_get(o,k); }\n");
    fprintf(out, "static char *_ltng_objh_field(const char *s, const char *k){ _ltng_objh *o=_ltng_objh_unbox(s); char *r=_ltng_ds_new(\"\"); if(o){ _ltng_ds_set(&r, _ltng_objh_get(o,k)); } return _ltng_arena_push(r); }\n");
    fprintf(out, "static char *_ltng_str(const char *s){ char *r=_ltng_ds_new(s?s:\"\"); return _ltng_arena_push(r); }\n");
    fprintf(out, "static void _ltng_handle_retain(const char *s){ if(!s) return; if(strncmp(s,\"__ltng_ah:\",10)==0){ _ltng_ah *_h=_ltng_ah_unbox(s); if(_h) _ltng_ah_retain(_h); } else if(strncmp(s,\"__ltng_objh:\",12)==0){ _ltng_objh *_o=_ltng_objh_unbox(s); if(_o) _ltng_objh_retain(_o); } }\n");
    fprintf(out, "static char *_ltng_elem_deepcopy(const char *v){ if(!v) return _ltng_arr_strdup(\"\"); _ltng_objh *o=_ltng_objh_unbox(v); if(o){ _ltng_objh *c=_ltng_objh_copy(o); if(c) c->hdr.rc=0; return _ltng_ds_fmt(\"__ltng_objh:%%llu\",(unsigned long long)(uintptr_t)c); } _ltng_ah *a=_ltng_ah_unbox(v); if(a){ _ltng_ah *c=_ltng_ah_new_copy(NULL,0,0); c->d=NULL; c->len=0; c->cap=0; _ltng_arr_ensure(&c->d,&c->len,&c->cap,a->len); for(int i=0;i<a->len;i++){ const char *_sv=_ltng_v_cstr(a->d[i]); _ltng_objh *_ov=_ltng_objh_unbox(_sv); _ltng_ah *_av=_ltng_ah_unbox(_sv); if(_ov||_av){ char *_cv=_ltng_elem_deepcopy(_sv); c->d[i]=_ltng_v_from_cstr_dyn(_cv); _ltng_arr_retain_v(c->d[i]); free(_cv); } else { c->d[i]=a->d[i]; if(c->d[i].s) c->d[i].s=_ltng_vstr_push(_ltng_ds_new(c->d[i].s)); } } c->len=a->len; if(c) c->hdr.rc=0; return _ltng_ds_fmt(\"__ltng_ah:%%llu\",(unsigned long long)(uintptr_t)c); } return _ltng_arr_strdup(v); }\n");
    fprintf(out, "static void _ltng_elem_release(char *s){ if(!s) return; _ltng_objh *o=_ltng_objh_unbox(s); if(o){ _ltng_objh_free(o); return; } _ltng_ah *a=_ltng_ah_unbox(s); if(a){ _ltng_ah_free(a); return; } }\n");
    fprintf(out, "static char *_ltng_elem_dup_retain(const char *v){ char *_nv=_ltng_elem_deepcopy(v?v:\"\"); _ltng_handle_retain(_nv); return _nv; }\n");
    fprintf(out, "static void _ltng_gc_mark_value(const char *s);\n");
    fprintf(out, "static void _ltng_gc_mark_ah(_ltng_ah *h){ if(!h||!_ltng_ah_is_live(h)||h->hdr.mark) return; h->hdr.mark=1; for(int i=0;i<h->len;i++) _ltng_gc_mark_value(_ltng_v_cstr(h->d[i])); }\n");
    fprintf(out, "static void _ltng_gc_mark_objh(_ltng_objh *o){ if(!o||!_ltng_objh_is_live(o)||o->hdr.mark) return; o->hdr.mark=1; for(int i=0;i<o->n;i++) _ltng_gc_mark_value(_ltng_v_cstr(o->v[i])); }\n");
    fprintf(out, "static void _ltng_gc_mark_value(const char *s){ if(!s) return; if(strncmp(s,\"__ltng_ah:\",10)==0){ _ltng_ah *h=_ltng_ah_unbox(s); if(h) _ltng_gc_mark_ah(h); return; } if(strncmp(s,\"__ltng_objh:\",12)==0){ _ltng_objh *o=_ltng_objh_unbox(s); if(o) _ltng_gc_mark_objh(o); return; } }\n");
    fprintf(out, "static void _ltng_gc_mark_orets(void);\n");
    fprintf(out, "static void _ltng_gc_mark_roots(void){ for(int i=0;i<_ltng_roots_len;i++){ void **slot=_ltng_roots[i].slot; if(!slot) continue; if(_ltng_roots[i].kind==2){ _ltng_ah *h=*(_ltng_ah**)slot; if(h) _ltng_gc_mark_ah(h); } else { char *v=*(char**)slot; if(v) _ltng_gc_mark_value(v); } } for(int i=0;i<_ltng_proots_len;i++){ void **slot=_ltng_proots[i].slot; if(!slot) continue; if(_ltng_proots[i].kind==2){ _ltng_ah *h=*(_ltng_ah**)slot; if(h) _ltng_gc_mark_ah(h); } else { char *v=*(char**)slot; if(v) _ltng_gc_mark_value(v); } } for(int i=0;i<_ltng_locals_len;i++) _ltng_gc_mark_value(_ltng_locals[i]); for(int i=0;i<_ltng_arena_len;i++) _ltng_gc_mark_value(_ltng_arena[i]); for(int i=0;i<_ltng_at_len;i++){ _ltng_ah *_ah=_ltng_at[i].h; if(_ah) _ltng_gc_mark_ah(_ah); } _ltng_gc_mark_value(_ltng_exc_type); _ltng_gc_mark_value(_ltng_exc_msg); _ltng_gc_mark_value(_ltng_exc_value); _ltng_gc_mark_value(_ltng_exc_trace); _ltng_gc_mark_value(_ltng_exc_func); for(int i=0;i<_ltng_exc_extra_n;i++){ _ltng_gc_mark_value(_ltng_exc_extra_k[i]); _ltng_gc_mark_value(_ltng_exc_extra_v[i]); } _ltng_gc_mark_orets(); }\n");
    fprintf(out, "static void _ltng_gc_report_unreachable(void){ int ua=0,uo=0; for(LtngHeapObj *p=_ltng_heap_live;p;p=p->next){ if(p->mark) continue; if(p->kind==(unsigned char)LTNG_HEAP_AH) ua++; else if(p->kind==(unsigned char)LTNG_HEAP_OBJH) uo++; } if(_ltng_mem_debug_on()) fprintf(stderr, \"[ltng-mem] unreachable_before_cleanup ah=%%d objh=%%d\\n\", ua, uo); }\n");
    fprintf(out, "static int _ltng_gc_mode = -1; static long long _ltng_gc_runs=0,_ltng_gc_freed_ah=0,_ltng_gc_freed_objh=0; static int _ltng_gc_enabled(void){ if(_ltng_gc_mode==-1){ const char *e=getenv(\"LTNG_GC\"); if(!e||!e[0]) _ltng_gc_mode=1; else if(strcmp(e,\"0\")==0||strcmp(e,\"off\")==0||strcmp(e,\"false\")==0) _ltng_gc_mode=0; else if(strcmp(e,\"force\")==0) _ltng_gc_mode=2; else _ltng_gc_mode=1; } return _ltng_gc_mode; }\n");
    fprintf(out, "static void _ltng_gc_collect(void){ int mode=_ltng_gc_enabled(); if(!mode) return; _ltng_gc_runs++; for(LtngHeapObj *p=_ltng_heap_live;p;p=p->next) p->mark=0; _ltng_gc_mark_roots(); LtngHeapObj *prev=NULL; LtngHeapObj *p=_ltng_heap_live; while(p){ LtngHeapObj *next=p->next; int collect=(!p->mark && (mode>=2 || p->rc<=0)); if(!collect){ prev=p; p=next; continue; } if(prev) prev->next=next; else _ltng_heap_live=next; if(p->kind==(unsigned char)LTNG_HEAP_AH){ _ltng_ah *h=(_ltng_ah*)p; if(_ltng_ah_live_n>0) _ltng_ah_live_n--; _ltng_gc_freed_ah++; if(h->d){ for(int j=0;j<h->len;j++){ _ltng_arr_release_v(h->d[j]); } free(h->d); h->d=NULL; } h->len=0; h->cap=0; h->hdr.magic=0; free(h); } else if(p->kind==(unsigned char)LTNG_HEAP_OBJH){ _ltng_objh *o=(_ltng_objh*)p; if(_ltng_objh_live_n>0) _ltng_objh_live_n--; _ltng_gc_freed_objh++; if(o->k && o->v){ for(int j=0;j<o->n;j++){ if(o->k[j]) free(o->k[j]); _ltng_arr_release_v(o->v[j]); } } if(o->k) free(o->k); if(o->v) free(o->v); o->k=NULL; o->v=NULL; o->n=0; o->cap=0; o->hdr.magic=0; free(o); } else { free(p); } p=next; } }\n");
    fprintf(out, "static void _ltng_mem_debug_report(const char *phase){ if(!_ltng_mem_debug_on()) return; if(_ltng_mem_debug>=2){ for(LtngHeapObj *p=_ltng_heap_live;p;p=p->next) p->mark=0; _ltng_gc_mark_roots(); int ua=0,uo=0; for(LtngHeapObj *p=_ltng_heap_live;p;p=p->next){ if(p->mark) continue; if(p->kind==(unsigned char)LTNG_HEAP_AH) ua++; else if(p->kind==(unsigned char)LTNG_HEAP_OBJH) uo++; } fprintf(stderr, \"[ltng-mem] %%s ah_live=%%d objh_live=%%d locals=%%d arena=%%d at=%%d cap_all=%%d roots=%%d unreachable_ah=%%d unreachable_objh=%%d gc_runs=%%lld gc_freed_ah=%%lld gc_freed_objh=%%lld\\n\", phase, _ltng_ah_live_n, _ltng_objh_live_n, _ltng_locals_len, _ltng_arena_len, _ltng_at_len, _ltng_cap_all_n, _ltng_roots_len, ua, uo, _ltng_gc_runs, _ltng_gc_freed_ah, _ltng_gc_freed_objh); return; } fprintf(stderr, \"[ltng-mem] %%s ah_live=%%d objh_live=%%d locals=%%d arena=%%d at=%%d cap_all=%%d roots=%%d gc_runs=%%lld gc_freed_ah=%%lld gc_freed_objh=%%lld\\n\", phase, _ltng_ah_live_n, _ltng_objh_live_n, _ltng_locals_len, _ltng_arena_len, _ltng_at_len, _ltng_cap_all_n, _ltng_roots_len, _ltng_gc_runs, _ltng_gc_freed_ah, _ltng_gc_freed_objh); }\n");
    fprintf(out, "static void _ltng_handles_cleanup(void){ while(_ltng_heap_live){ LtngHeapObj *p=_ltng_heap_live; _ltng_heap_live=p->next; if(p->kind==(unsigned char)LTNG_HEAP_AH){ _ltng_ah *h=(_ltng_ah*)p; if(_ltng_ah_live_n>0) _ltng_ah_live_n--; if(h->d){ for(int j=0;j<h->len;j++){ _ltng_arr_release_v(h->d[j]); } free(h->d); h->d=NULL; } h->len=0; h->cap=0; h->hdr.magic=0; h->hdr.next=NULL; free(h); } else if(p->kind==(unsigned char)LTNG_HEAP_OBJH){ _ltng_objh *o=(_ltng_objh*)p; if(_ltng_objh_live_n>0) _ltng_objh_live_n--; for(int i=0;i<o->n;i++){ if(o->k&&o->k[i]) free(o->k[i]); _ltng_arr_release_v(o->v[i]); } if(o->k) free(o->k); if(o->v) free(o->v); o->k=NULL; o->v=NULL; o->n=0; o->cap=0; o->hdr.magic=0; o->hdr.next=NULL; free(o); } else { free(p); } } _ltng_ah_live_n=0; _ltng_objh_live_n=0; if(_ltng_mem_debug_on()){ fprintf(stderr, \"[ltng-mem] after_cleanup ah_live=%%d objh_live=%%d roots=%%d\\n\", _ltng_ah_live_n, _ltng_objh_live_n, _ltng_roots_len); } }\n");
    fprintf(out, "\n");

    /* Staging storage for object-returning functions */
    if (program->functions) {
        for (ASTNode *fn = program->functions; fn; fn = fn->next) {
            ObjSchema *sc = fn_return_obj_schema(fn);
            if (!sc) continue;
            char *stage_base = _ltng_cfmt("__ltng_oret_%s", fn->name ? fn->name : "");
            fprintf(out, "static char *%s = NULL;\n", stage_base);
            for (int i = 0; i < sc->count; i++) {
                char *dst_f = obj_resolve_field_alloc(stage_base, sc->fields[i].name);
                fprintf(out, "static char *%s = NULL;\n", dst_f);
                free(dst_f);
            }
            free(stage_base);
        }
        fprintf(out, "\n");
    }
    /* GC root marking for object-return staging globals */
    fprintf(out, "static void _ltng_gc_mark_orets(void){\n");
    if (program->functions) {
        for (ASTNode *fn = program->functions; fn; fn = fn->next) {
            ObjSchema *sc = fn_return_obj_schema(fn);
            if (!sc) continue;
            char *stage_base = _ltng_cfmt("__ltng_oret_%s", fn->name ? fn->name : "");
            fprintf(out, "    _ltng_gc_mark_value(%s);\n", stage_base);
            for (int i = 0; i < sc->count; i++) {
                char *dst_f = obj_resolve_field_alloc(stage_base, sc->fields[i].name);
                fprintf(out, "    _ltng_gc_mark_value(%s);\n", dst_f);
                free(dst_f);
            }
            free(stage_base);
        }
    }
    fprintf(out, "}\n\n");

    /* File-scope top-level vars (visible to functions). */
    if (program->head) {
        int _had = 0;
        for (ASTNode *st = program->head; st; st = st->next) {
            if (st->type != NODE_CONST && st->type != NODE_LET) continue;
            if (st->type == NODE_CONST) continue; /* consts handled below (flat scope) */
            if (!top_level_name_used_in_functions(program->functions, st->name)) continue;
            if (st->var_type == TYPE_ARRAY) {
                fprintf(out, "static _ltng_ah *%s__ah = NULL;\n", st->name);
                _had = 1;
            } else if (st->var_type == TYPE_OBJECT) {
                ObjSchema *sc = obj_lookup(st->name);
                fprintf(out, "static char *%s = NULL;\n", st->name);
                if (sc) cg_emit_static_obj_field_decls(out, st->name, sc);
                _had = 1;
            } else {
                fprintf(out, "static char *%s = NULL;\n", st->name);
                _had = 1;
            }
        }
        if (_had) fprintf(out, "\n");
    }

    /* File-scope flat consts (declared in any scope, visible in all scopes). */
    {
        AstPtrList _consts = {0};
        collect_const_nodes(program->head, &_consts);
        collect_const_nodes(program->functions, &_consts);
        int _had = 0;
        for (int i = 0; i < _consts.count; i++) {
            ASTNode *st = _consts.items[i];
            if (!st || !st->name) continue;
            if (const_name_emitted(&_consts, i, st->name)) continue;
            if (st->var_type == TYPE_ARRAY) {
                fprintf(out, "static _ltng_ah *%s__ah = NULL;\n", st->name);
                _had = 1;
            } else if (st->var_type == TYPE_OBJECT) {
                ObjSchema *sc = obj_lookup(st->name);
                fprintf(out, "static char *%s = NULL;\n", st->name);
                if (sc) cg_emit_static_obj_field_decls(out, st->name, sc);
                _had = 1;
            } else {
                fprintf(out, "static char *%s = NULL;\n", st->name);
                _had = 1;
            }
        }
        if (_had) fprintf(out, "\n");
        free(_consts.items);
    }

    /* Indirect call dispatcher prototype */
    fprintf(out, "static LtngValue __ltng_call_indirect(const char *target, LtngValue _ret, int _ltng_cl, int _ltng_cc, int argc, ...);\n\n");

    /* Emit function prototypes and definitions */
    if (program->functions) {
        int fncount = 0; for (ASTNode *fn = program->functions; fn; fn = fn->next) fncount++;
        ASTNode **fns = (ASTNode**)malloc(sizeof(ASTNode*) * (fncount > 0 ? fncount : 1));
        int fni = 0; for (ASTNode *fn = program->functions; fn; fn = fn->next) fns[fni++] = fn;
        /* prototypes */
        for (int i = fncount - 1; i >= 0; i--) {
            ASTNode *fn = fns[i];
            int _ret_arr = (fn->return_type == TYPE_ARRAY);
            (void)_ret_arr;
            fprintf(out, "static LtngValue %s(LtngValue _ret, int _ltng_cl, int _ltng_cc",
                fn->name);
            for (int ci = 0; ci < fn->capture_count; ci++)
                fprintf(out, ", const char *_cap_%d", ci);
            for (ASTNode *p = fn->params; p; p = p->next) {
                fprintf(out, ", LtngValue _a_%s", p->name);
            }
            if (fn->is_variadic)
                fprintf(out, ", int _ltng_restc, const char **_ltng_restv");
            fprintf(out, ");\n");
        }
        fprintf(out, "\n");
        for (int i = fncount - 1; i >= 0; i--) {
            ASTNode *fn = fns[i];
            g_codegen_current_fn = fn;
            g_codegen_all_fns = program->functions;
            int _ret_arr = (fn->return_type == TYPE_ARRAY);
            (void)_ret_arr;
            fprintf(out, "static LtngValue %s(LtngValue _ret, int _ltng_cl, int _ltng_cc",
                fn->name);
            for (int ci = 0; ci < fn->capture_count; ci++)
                fprintf(out, ", const char *_cap_%d", ci);
            for (ASTNode *p = fn->params; p; p = p->next) {
                fprintf(out, ", LtngValue _a_%s", p->name);
            }
            if (fn->is_variadic)
                fprintf(out, ", int _ltng_restc, const char **_ltng_restv");
            fprintf(out, ") {\n");
            fprintf(out, "    (void)_ret;\n");
            fprintf(out, "    _ltng_fn_push(\"");
            write_c_string_raw(out, fn->for_var[0] ? fn->for_var : fn->name);
            fprintf(out, "\", _ltng_cl, _ltng_cc);\n");
            fprintf(out, "    _ltng_frame_push();\n");
            if (_ret_arr)
                fprintf(out, "    _ltng_ah *_ltng_retval = NULL;\n");
            else {
                fprintf(out, "    char *_ltng_retval = _ltng_ds_new(\"\");\n");
                fprintf(out, "    _ltng_locals_track_slot(&_ltng_retval);\n");
            }
            /* bind captured variables (shared/mutable - decode box pointer) */
            for (int ci = 0; ci < fn->capture_count; ci++) {
                fprintf(out, "    char **__box_%s = (char**)_ltng_str_to_ptr(_cap_%d);\n", fn->captures[ci], ci);
                fprintf(out, "    char *%s = (__box_%s && *__box_%s) ? *__box_%s : _ltng_ds_new(\"\");\n",
                    fn->captures[ci], fn->captures[ci], fn->captures[ci], fn->captures[ci]);
                fprintf(out, "    if(__box_%s){ if(!*__box_%s) *__box_%s = %s; _ltng_cap_track(&%s, __box_%s); }\n",
                    fn->captures[ci], fn->captures[ci], fn->captures[ci], fn->captures[ci], fn->captures[ci], fn->captures[ci]);
            }
            for (ASTNode *p = fn->params; p; p = p->next) {
                if (p->var_type == TYPE_ARRAY) {
                    fprintf(out, "    _ltng_ah *%s__ah = _ltng_v_ah(_a_%s); if(!%s__ah) %s__ah = _ltng_ah_new_copy(NULL,0,0);\n",
                        p->name, p->name, p->name, p->name);
                    fprintf(out, "    _ltng_at_track(&%s__ah);\n", p->name);
                    /* also bind as dynamic string for object-property access on dynamic params */
                    if (p->array_dim_count <= 0) {
                        fprintf(out, "    LtngValue _ltng_vp_%s = _a_%s;\n", p->name, p->name);
                        fprintf(out, "    char *%s = _ltng_ds_new(_ltng_v_cstr(_ltng_vp_%s));\n", p->name, p->name);
                        fprintf(out, "    _ltng_locals_track_slot(&%s);\n", p->name);
                    }
                } else if (is_var_captured_by_nested(fn, program->functions, p->name)) {
                    fprintf(out, "    LtngValue _ltng_vp_%s = _a_%s;\n", p->name, p->name);
                    fprintf(out, "    char *%s = _ltng_ds_new(_ltng_v_cstr(_ltng_vp_%s));\n", p->name, p->name);
                    fprintf(out, "    _ltng_locals_track_slot(&%s);\n", p->name);
                } else {
                    fprintf(out, "    LtngValue _ltng_vp_%s = _a_%s;\n", p->name, p->name);
                    fprintf(out, "    char *%s = _ltng_ds_new(_ltng_v_cstr(_ltng_vp_%s));\n", p->name, p->name);
                    fprintf(out, "    _ltng_locals_track_slot(&%s);\n", p->name);
                }
            }
            /* Build the variadic rest parameter as a dynamic array. */
            if (fn->is_variadic && fn->variadic_name[0]) {
                char *rest_cname = mangle_name_alloc(fn->variadic_name);
                fprintf(out, "    _ltng_ah *%s__ah = _ltng_ah_new(_ltng_restc > 0 ? _ltng_restc : 1);\n", rest_cname);
                fprintf(out, "    for (int __ri = 0; __ri < _ltng_restc; __ri++) _ltng_arr_push(&%s__ah->d, &%s__ah->len, &%s__ah->cap, _ltng_restv ? _ltng_restv[__ri] : \"\");\n",
                    rest_cname, rest_cname, rest_cname);
                fprintf(out, "    _ltng_at_track(&%s__ah);\n", rest_cname);
                free(rest_cname);
            }
            /* declare object field variables for object-typed parameters */
            for (ASTNode *p = fn->params; p; p = p->next) {
                /* find the parameter index */
                int pidx = 0;
                for (ASTNode *pp = fn->params; pp && pp != p; pp = pp->next) pidx++;
                /* Merge schemas from all call sites that pass an object to this parameter */
                ObjSchema combined;
                int fcount = merge_param_schemas(&combined, fn->name, pidx);
                if (fcount > 0) {
                    for (int fi = 0; fi < combined.count; fi++) {
                        char *fv = obj_resolve_field_alloc(p->name, combined.fields[fi].name);
                        fprintf(out, "    char *%s = _ltng_ds_new(\"", fv);
                        { const char *v=combined.fields[fi].value; for(;*v;v++){ if(*v=='\\'||*v=='\"') fputc('\\',out); if(*v=='\n'){fputs("\\n",out);} else if(*v=='\t'){fputs("\\t",out);} else fputc(*v,out);} }
                        fprintf(out, "\");\n");
                        fprintf(out, "    _ltng_locals_track_slot(&%s);\n", fv);
                        free(fv);
                    }
                }
            }
            /* Locals are declared inline at let/const emission to support block scopes/shadowing. */
            {
                int saved_cleanup = g_cleanup_count;
                int saved_loop = g_loop_depth;
                int saved_infn = g_codegen_in_function;
                g_cleanup_count = 0;
                g_loop_depth = 0;
                g_codegen_in_function = 1;
                if (fn->body) emit_block(out, fn->body, table, 1);
                g_cleanup_count = saved_cleanup;
                g_loop_depth = saved_loop;
                g_codegen_in_function = saved_infn;
            }
            if (fn->base_is_array && fn->params && fn->params->name[0]) {
                if (_ret_arr)
                    fprintf(out, "    _ltng_retval = _ltng_ah_new_copy(%s__ah->d, %s__ah->len, %s__ah->cap);\n",
                        fn->params->name, fn->params->name, fn->params->name);
                else
                    fprintf(out, "    _ltng_ds_set(&_ltng_retval, _ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap));\n",
                        fn->params->name, fn->params->name, fn->params->name);
            }
            fprintf(out, "    _ltng_fn_pop();\n");
            if (_ret_arr) fprintf(out, "    if (_ltng_retval) _ltng_ah_retain(_ltng_retval);\n");
            fprintf(out, "    _ltng_arena_pop_frame();\n");
            if (!_ret_arr) fprintf(out, "    _ltng_locals_untrack(_ltng_retval);\n");
            fprintf(out, "    _ltng_locals_pop_frame();\n");
            fprintf(out, "    _ltng_cap_pop_frame();\n");
            fprintf(out, "    _ltng_at_pop_frame();\n");
            fprintf(out, "    _ltng_roots_pop_frame();\n");
            if (_ret_arr)
                fprintf(out, "    return _ltng_v_array(_ltng_retval ? _ltng_retval : _ltng_ah_new_copy(NULL, 0, 0));\n");
            else
                { int _rth = (int)fn->return_type; if (!fn->has_return_type && _rth == 3) _rth = 7;
                  fprintf(out, "    return _ltng_v_box_ret(_ltng_arena_push(_ltng_retval), %d);\n", _rth); }
            fprintf(out, "}\n\n");
        }
        g_codegen_current_fn = NULL;
        g_codegen_all_fns = NULL;
        free(fns);
    }

    /* Indirect call dispatcher for dynamic function values */
    fprintf(out, "static LtngValue __ltng_call_indirect(const char *target, LtngValue _ret, int _ltng_cl, int _ltng_cc, int argc, ...) {\n");
    fprintf(out, "    (void)_ret;\n");
    fprintf(out, "    if (argc < 0) argc = 0;\n");
    fprintf(out, "    LtngValue *_argv = (LtngValue*)malloc(sizeof(LtngValue) * ((size_t)argc > 0 ? (size_t)argc : 1));\n");
    fprintf(out, "    if (!_argv) { _ltng_throw_value(\"Error\", \"Out of memory in indirect call\", _ltng_cl, _ltng_cc); return _ltng_v_null(); }\n");
    fprintf(out, "    va_list ap; va_start(ap, argc); for (int i=0;i<argc;i++){ _argv[i] = va_arg(ap, LtngValue); } va_end(ap);\n");
    fprintf(out, "    if (!target) target = \"\";\n");
    fprintf(out, "    char *_tname_buf = _ltng_ds_new(target);\n");
    fprintf(out, "    char *_tname = _tname_buf;\n");
    fprintf(out, "    int _caps_cap = 8; const char **_caps = (const char**)malloc(sizeof(const char*)*(size_t)_caps_cap); int _ncaps = 0;\n");
    fprintf(out, "    if (!_caps) { free(_tname_buf); free(_argv); _ltng_throw_value(\"Error\", \"Out of memory in indirect call\", _ltng_cl, _ltng_cc); return _ltng_v_null(); }\n");
    fprintf(out, "    for (int _ci=0; _ci<_caps_cap; _ci++) _caps[_ci] = \"\";\n");
    fprintf(out, "    char *_sep = strchr(_tname, 1);\n");
    fprintf(out, "    if (_sep) { *_sep = 0; char *_p = _sep + 1; while (_p && *_p) { if (_ncaps >= _caps_cap) { int _nc=_caps_cap*2; const char **_tmp=(const char**)realloc(_caps,sizeof(const char*)*(size_t)_nc); if(!_tmp) break; _caps=_tmp; _caps_cap=_nc; for(int _fi=_ncaps;_fi<_caps_cap;_fi++) _caps[_fi]=\"\"; } char *_n = strchr(_p, 1); if (_n) { *_n = 0; _caps[_ncaps++] = _p; _p = _n + 1; } else { _caps[_ncaps++] = _p; break; } } }\n");
    if (program->functions) {
        int fncount_d = 0; for (ASTNode *fn = program->functions; fn; fn = fn->next) fncount_d++;
        ASTNode **fns_d = (ASTNode**)malloc(sizeof(ASTNode*) * (fncount_d > 0 ? fncount_d : 1));
        int fnj = 0; for (ASTNode *fn = program->functions; fn; fn = fn->next) fns_d[fnj++] = fn;
        for (int i = fncount_d - 1; i >= 0; i--) {
            ASTNode *fn = fns_d[i];
            int pc = 0;
            for (ASTNode *p = fn->params; p; p = p->next) pc++;
            int _ret_arr = (fn->return_type == TYPE_ARRAY);
            (void)_ret_arr;
            if (fn->is_variadic) {
                fprintf(out, "    if (strcmp(_tname, \"%s\") == 0) {\n", fn->name);
                fprintf(out, "        int __rn = argc - %d; if (__rn < 0) __rn = 0;\n", pc);
                fprintf(out, "        const char **__rv = (const char**)malloc(sizeof(const char*) * ((size_t)__rn > 0 ? (size_t)__rn : 1));\n");
                fprintf(out, "        if (!__rv) { free(_tname_buf); free(_argv); free(_caps); _ltng_throw_value(\"Error\", \"Out of memory in indirect call\", _ltng_cl, _ltng_cc); return _ltng_v_null(); }\n");
                fprintf(out, "        for (int __i = 0; __i < __rn; __i++) __rv[__i] = _ltng_v_cstr(_argv[%d + __i]);\n", pc);
                fprintf(out, "        LtngValue _ir = %s(_ltng_v_null(), _ltng_cl, _ltng_cc", fn->name);
                for (int ci = 0; ci < fn->capture_count; ci++) fprintf(out, ", _caps[%d]", ci);
                {
                    int pi = 0;
                    for (ASTNode *p = fn->params; p; p = p->next, pi++) {
                        fprintf(out, ", _argv[%d]", pi);
                    }
                }
                fprintf(out, ", __rn, (const char**)__rv);\n");
                fprintf(out, "        free(__rv); free(_tname_buf); free(_argv); free(_caps); return _ir;\n");
                fprintf(out, "    }\n");
            } else {
                fprintf(out, "    if (strcmp(_tname, \"%s\") == 0) {\n", fn->name);
                fprintf(out, "        LtngValue _ir = %s(_ltng_v_null(), _ltng_cl, _ltng_cc", fn->name);
                for (int ci = 0; ci < fn->capture_count; ci++) fprintf(out, ", _caps[%d]", ci);
                {
                    int pi = 0;
                    for (ASTNode *p = fn->params; p; p = p->next, pi++) {
                        fprintf(out, ", _argv[%d]", pi);
                    }
                }
                fprintf(out, ");\n");
                fprintf(out, "        free(_tname_buf); free(_argv); free(_caps); return _ir;\n");
                fprintf(out, "    }\n");
            }
        }
        free(fns_d);
    }
    fprintf(out, "    free(_tname_buf); free(_argv); free(_caps);\n");
    fprintf(out, "    _ltng_throw_value(\"Error\", \"Unknown function in indirect call\", _ltng_cl, _ltng_cc);\n");
    fprintf(out, "    return _ltng_v_null();\n");
    fprintf(out, "}\n\n");


    fprintf(out, "int main(void) {\n");
    fprintf(out, "    _ltng_fn_push(\"main\", 1, 1);\n");
    fprintf(out, "    _ltng_frame_push();\n");
    g_cleanup_count = 0;
    g_loop_depth = 0;
    g_codegen_in_function = 0;

    for (int i = 0; i < table->count; i++) {
        int _is_global_promoted = symbol_table_is_const(table, table->vars[i].name) ||
            top_level_name_used_in_functions(program->functions, table->vars[i].name);
        if (table->vars[i].type == TYPE_ARRAY) {
            /* Array variables are declared in codegen_assign with their full
               array declaration. Skip here to avoid duplicate declaration. */
            if (symbol_table_is_const(table, table->vars[i].name)) {
                fprintf(out, "    _ltng_at_track_pin(&%s__ah);\n", table->vars[i].name);
            }
            continue;
        }
        if (table->vars[i].type == TYPE_OBJECT) {
            ObjSchema *sc = obj_lookup(table->vars[i].name);
            const char *dv = sc ? sc->default_val : "";
            if (_is_global_promoted) {
                fprintf(out, "    %s = _ltng_ds_new(\"", table->vars[i].name);
            } else {
                fprintf(out, "    char *%s = _ltng_ds_new(\"", table->vars[i].name);
            }
            write_c_string(out, dv);
            fprintf(out, "\");\n");
            fprintf(out, "    _ltng_locals_track_slot(&%s);\n", table->vars[i].name);
            if (sc) {
                cg_emit_preamble_obj_fields(out, table->vars[i].name, sc, _is_global_promoted);
                mark_obj_fields_declared(table->vars[i].name);
            }
        } else {
            if (_is_global_promoted) {
                fprintf(out, "    %s = _ltng_ds_new(\"", table->vars[i].name);
            } else {
                fprintf(out, "    char *%s = _ltng_ds_new(\"", table->vars[i].name);
            }
            write_c_string(out, default_for(table->vars[i].type));
            fprintf(out, "\");\n");
            fprintf(out, "    _ltng_locals_track_slot(&%s);\n", table->vars[i].name);
        }
    }
    if (table->count > 0) fprintf(out, "\n");

    emit_block(out, program->head, table, 1);

    fprintf(out, "    _ltng_mem_debug_report(\"before_pop\");\n");
    fprintf(out, "    _ltng_fn_pop();\n");
    fprintf(out, "    _ltng_arena_pop_frame();\n");
    fprintf(out, "    _ltng_locals_pop_frame();\n");
    fprintf(out, "    _ltng_cap_pop_frame();\n");
    fprintf(out, "    _ltng_at_pop_frame();\n");
    fprintf(out, "    _ltng_roots_pop_frame();\n");
    fprintf(out, "    _ltng_cap_cleanup();\n");
    fprintf(out, "    _ltng_locals_cleanup();\n");
    fprintf(out, "    _ltng_at_cleanup();\n");
    fprintf(out, "    _ltng_roots_cleanup();\n");
    fprintf(out, "    _ltng_arena_cleanup();\n");
    fprintf(out, "    _ltng_handles_cleanup();\n");
    fprintf(out, "    return 0;\n");
    fprintf(out, "}\n");
}
