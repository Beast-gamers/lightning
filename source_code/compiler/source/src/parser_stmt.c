#include <unistd.h>
#include "parser_internal.h"



#define SNPRINTF_FULL(buf,cap,...) do{ char *_sf=_ltng_cfmt(__VA_ARGS__); if(_sf){ free(buf); buf=_sf; (cap)=(int)strlen(_sf)+1; } else { (cap)=(buf)?(int)strlen(buf)+1:0; } }while(0)
#define STMT_APPEND(buf,cap,pos,...) do{ int _sa_n; for(;;){ _sa_n=snprintf((buf)+(pos),(cap)-(pos),__VA_ARGS__); if(_sa_n<0){(buf)[pos]=0;break;} if(_sa_n>=(cap)-(pos)){int _sa_nc=(cap)*2; if(_sa_nc<(pos)+_sa_n+1)_sa_nc=(pos)+_sa_n+1; char*_sa_nb=(char*)realloc((buf),_sa_nc); if(!_sa_nb)break; (buf)=_sa_nb; (cap)=_sa_nc; continue;} (pos)+=_sa_n; break;} }while(0)

static char *obj_key_c_escape_stmt(const char *s) {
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

static char *ltng_trim_ws_dup_stmt(const char *s) {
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

static int ltng_is_bare_ident_src_stmt(const char *s) {
    if (!s || !*s) return 0;
    if (!(isalpha((unsigned char)s[0]) || s[0] == '_')) return 0;
    for (const char *p = s + 1; *p; p++) {
        if (!(isalnum((unsigned char)*p) || *p == '_')) return 0;
    }
    return 1;
}

static char *ltng_unwrap_num_ident_stmt(const char *expr) {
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

static char *ltng_kstr_expr_stmt(const char *kexpr, VarType kvt2) {
    if (!kexpr) kexpr = "\"\"";
    char *uid = ltng_unwrap_num_ident_stmt(kexpr);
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



int try_parse_typeof(Lexer *lexer, SymbolTable *table, Token *result) {
    int saved_pos = lexer->current;
    Token typeof_tok = lexer_peek(lexer);
    if (typeof_tok.type != TOKEN_IDENT || strcmp(typeof_tok.value, "typeof") != 0)
        return 0;

    lexer_next(lexer);

    Token open = lexer_next(lexer);
    if (open.type != TOKEN_LPAREN) {
        error_state_add(parser_errors, open.line, open.col,
            "Expected '(' after typeof");
        lexer->current = saved_pos;
        return 0;
    }

    Token arg = lexer_next(lexer);

    if (arg.type == TOKEN_IDENT && strcmp(arg.value, "typeof") == 0) {
        lexer->current--;
        Token inner_result = (Token){0};
        if (try_parse_typeof(lexer, table, &inner_result)) {
            Token close = lexer_next(lexer);
            if (close.type != TOKEN_RPAREN) {
                error_state_add(parser_errors, arg.line, arg.col,
                    "Expected ')' after typeof argument");
                lexer->current = saved_pos;
                return 0;
            }
            result->type = TOKEN_STRING;
            { free(result->value); result->value = ltng_strdup("string"); }
            result->line = typeof_tok.line;
            result->col = typeof_tok.col;
            return 1;
        }
        lexer->current = saved_pos;
        return 0;
    }

    /* Type conversion call inside typeof: typeof(toint(...)) → int,
       typeof(tostring(...)) → string, typeof(tobool(...)) → bool.
       Fast-path only when the conversion call is the sole typeof argument. */
    if (arg.type == TOKEN_IDENT && is_type_conversion(arg.value) &&
        lexer_peek(lexer).type == TOKEN_LPAREN) {
        int conv_scan_saved = lexer->current; /* before consuming conversion '(' */
        lexer_next(lexer); /* consume ( */
        Token first_inner = lexer_peek(lexer);
        int inner_tokens = 0;
        int inner_depth = 0;
        int depth = 1;
        while (lexer->current < lexer->count && depth > 0) {
            Token itok = lexer_peek(lexer);
            if (itok.type == TOKEN_LPAREN) depth++;
            else if (itok.type == TOKEN_RPAREN) { depth--; if (depth == 0) break; }
            else if (itok.type == TOKEN_NEWLINE || itok.type == TOKEN_EOF) break;
            if (depth == 1 && inner_depth == 0) { inner_tokens++; }
            if (itok.type == TOKEN_LPAREN || itok.type == TOKEN_LBRACKET) inner_depth++;
            else if (itok.type == TOKEN_RPAREN || itok.type == TOKEN_RBRACKET) { if (inner_depth > 0) inner_depth--; }
            lexer_next(lexer);
        }
        if (lexer->current < lexer->count && lexer_peek(lexer).type == TOKEN_RPAREN) {
            lexer_next(lexer); /* consume inner ) of conversion */
        }
        /* Sole argument only if next token closes typeof */
        if (lexer->current < lexer->count && lexer_peek(lexer).type == TOKEN_RPAREN) {
            if ((strcmp(arg.value, "toint") == 0 || strcmp(arg.value, "int") == 0 ||
                 strcmp(arg.value, "tofloat") == 0 || strcmp(arg.value, "float") == 0 || strcmp(arg.value, "tonum") == 0 || strcmp(arg.value, "num") == 0) &&
                inner_tokens == 1 && first_inner.type == TOKEN_STRING) {
                const char *sv = first_inner.value;
                int slen = (int)strlen(sv);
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
                    char *msg = _ltng_cfmt("Invalid conversion: cannot convert \"%s\" with %s", sv, arg.value);
                    error_state_add(parser_errors, arg.line, arg.col, msg ? msg : "");
                    free(msg);
                }
            }
            lexer_next(lexer); /* consume outer ) of typeof */
            VarType cvt;
            if (strcmp(arg.value, "toint") == 0 || strcmp(arg.value, "int") == 0) cvt = TYPE_INT;
            else if (strcmp(arg.value, "tofloat") == 0 || strcmp(arg.value, "float") == 0) cvt = TYPE_FLOAT;
            else if (strcmp(arg.value, "tonum") == 0 || strcmp(arg.value, "num") == 0) cvt = TYPE_NUM;
            else if (strcmp(arg.value, "tostring") == 0 || strcmp(arg.value, "string") == 0) cvt = TYPE_STRING;
            else if (strcmp(arg.value, "tochar") == 0 || strcmp(arg.value, "char") == 0) cvt = TYPE_CHAR;
            else cvt = TYPE_BOOL; /* tobool/bool */
            result->type = TOKEN_STRING;
            { free(result->value); result->value = ltng_strdup(var_type_name(cvt)); }
            result->line = typeof_tok.line;
            result->col = typeof_tok.col;
            return 1;
        }
        /* Not a sole conversion-call argument (e.g. typeof(toint(x) + 1));
           restore and let general expression parsing handle it. */
        lexer->current = conv_scan_saved;
        goto typeof_general_expr;
    }

    /* User-defined function call inside typeof: typeof(add(1, 2)) */
    if (arg.type == TOKEN_IDENT && lexer_peek(lexer).type == TOKEN_LPAREN) {
        /* Check if this is a known/callable function */
        if (find_function_ast_by_name(arg.value) || is_callable_ident(table, arg.value) || is_function_name_scoped(table, arg.value)) {
            int call_saved = lexer->current; /* before consuming ( */
            /* Try to fully parse the call for type specialization */
            int saved_errors = parser_errors ? parser_errors->count : 0;
            lexer_next(lexer); /* consume ( */
            ASTNode *tcall = parse_call_node(lexer, table, arg.value, arg.line, arg.col, NULL);
            Token close2 = lexer_peek(lexer);
            if (close2.type == TOKEN_RPAREN) {
                lexer_next(lexer); /* consume outer ) of typeof */
                VarType ftype = infer_call_result_type(tcall);
                {
                    /* dynamic: emit runtime typeof from LtngValue return */
                    char *_cb = (char*)malloc(256); int _cbcap=256; if(_cb) _cb[0]=0;
                    /* build raw LtngValue call expression */
                    if (strcmp(tcall->name, "__ltng_indirect") == 0) {
                        int _argc = 0; for (ASTNode *_a=tcall->args; _a; _a=_a->next) _argc++;
                        int _cpos = 0; STMT_APPEND(_cb, _cbcap, _cpos, "__ltng_call_indirect(%s, _ltng_v_null(), %d, %d, %d", tcall->for_var, tcall->line>0?tcall->line:1, tcall->col>0?tcall->col:1, _argc);
                        for (ASTNode *_a=tcall->args; _a; _a=_a->next) { STMT_APPEND(_cb,_cbcap,_cpos,", "); append_arg_expr(&_cb,&_cpos,&_cbcap,_a,0, table); }
                        STMT_APPEND(_cb,_cbcap,_cpos,")");
                    } else {
                        int _cpos = 0;
                        STMT_APPEND(_cb,_cbcap,_cpos, "%s(_ltng_v_null(), %d, %d", tcall->name, tcall->line>0?tcall->line:1, tcall->col>0?tcall->col:1);
                        {
                            ASTNode *_cfn = find_function_ast_by_name(tcall->name);
                            if (_cfn && _cfn->capture_count > 0) {
                                for (int _ci = 0; _ci < _cfn->capture_count; _ci++)
                                    STMT_APPEND(_cb,_cbcap,_cpos, ", _ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s))", _cfn->captures[_ci]);
                            }
                        }
                        for (ASTNode *_a=tcall->args; _a; _a=_a->next) { STMT_APPEND(_cb,_cbcap,_cpos,", "); append_arg_expr(&_cb,&_cpos,&_cbcap,_a,0, table); }
                        STMT_APPEND(_cb,_cbcap,_cpos,")");
                    }
                    char *_rt = _ltng_cfmt("\1RT:_ltng_v_typeof_s(%s)", _cb ? _cb : "_ltng_v_null()");
                    free(_cb);
                    result->type = TOKEN_STRING;
                    { free(result->value); result->value = _rt ? _rt : ltng_strdup("null"); }
                    result->line = typeof_tok.line;
                    result->col = typeof_tok.col;
                    return 1;
                }
                result->type = TOKEN_STRING;
                { free(result->value); result->value = ltng_strdup(var_type_name(ftype == TYPE_NULL ? TYPE_STRING : ftype)); }
                result->line = typeof_tok.line;
                result->col = typeof_tok.col;
                return 1;
            }
            /* Not a sole call argument (e.g. typeof(func() + 1)); restore and let general expression parsing handle it. */
            lexer->current = call_saved;
            if (parser_errors && parser_errors->count > saved_errors) parser_errors->count = saved_errors;
        }
    }

    /* Array element access: typeof(arr[i]) / typeof(arr[i][j]) */
    if (arg.type == TOKEN_IDENT && lexer_peek(lexer).type == TOKEN_LBRACKET) {
        char *mangled_arr = mangle_name_alloc(arg.value);
        if (symbol_table_has(table, mangled_arr) && symbol_table_get(table, mangled_arr) == TYPE_ARRAY) {
            int idx_saved = lexer->current;
            int ok = 1;
            int index_count = 0;
            while (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                index_count++;
                lexer_next(lexer); /* [ */
                int depth = 1;
                while (lexer->current < lexer->count && depth > 0) {
                    Token itok = lexer_peek(lexer);
                    if (itok.type == TOKEN_LBRACKET) depth++;
                    else if (itok.type == TOKEN_RBRACKET) { depth--; if (depth == 0) break; }
                    else if (itok.type == TOKEN_NEWLINE || itok.type == TOKEN_EOF) { ok = 0; break; }
                    lexer_next(lexer);
                }
                if (!ok || lexer_peek(lexer).type != TOKEN_RBRACKET) { ok = 0; break; }
                lexer_next(lexer); /* ] */
            }
            Token rclose = lexer_peek(lexer);
            if (ok && rclose.type == TOKEN_RPAREN) {
                lexer_next(lexer); /* consume ) */
                int *dims = NULL;
                int dim_count = 0;
                int have_dims = symbol_table_get_array_dims(table, mangled_arr, &dims, &dim_count);
                if (have_dims && index_count != dim_count) {
                    char *errmsg = _ltng_cfmt("Array '%s' has %d dimension(s) but %d index(es) were given", arg.value, dim_count, index_count);
                    error_state_add(parser_errors, typeof_tok.line, typeof_tok.col, errmsg ? errmsg : "");
                    free(errmsg);
                }
                VarType aet = symbol_table_get_array_elem_type(table, mangled_arr);
                if (aet == TYPE_NULL) aet = TYPE_STRING;
                result->type = TOKEN_STRING;
                { free(result->value); result->value = ltng_strdup(var_type_name(aet)); }
                result->line = typeof_tok.line;
                result->col = typeof_tok.col;
                return 1;
            }
            lexer->current = idx_saved;
        }
    }

    /* Simple single-token argument followed by ) */
    Token close = lexer_peek(lexer);
    if (close.type == TOKEN_RPAREN) {
        lexer_next(lexer); /* consume ) */
        VarType vtype;
        if (arg.type == TOKEN_IDENT && is_bool_value(arg.value)) {
            vtype = TYPE_BOOL;
        } else if (arg.type == TOKEN_IDENT && is_ltng_reserved(arg.value)) {
            result->type = TOKEN_STRING;
            if (strcmp(arg.value, "null") == 0) {
                free(result->value); result->value = ltng_strdup("null");
            } else {
                free(result->value); result->value = ltng_strdup("reserved");
            }
            result->line = typeof_tok.line;
            result->col = typeof_tok.col;
            return 1;
        } else if (arg.type == TOKEN_WRITE || arg.type == TOKEN_READ ||
                   arg.type == TOKEN_LET || arg.type == TOKEN_CONST ||
                   arg.type == TOKEN_SET) {
            result->type = TOKEN_STRING;
            { free(result->value); result->value = ltng_strdup("reserved"); }
            result->line = typeof_tok.line;
            result->col = typeof_tok.col;
            return 1;
        } else if (arg.type == TOKEN_IDENT || token_is_name(arg)) {
            char *mangled = mangle_name_alloc(arg.value);
            if (!symbol_table_has(table, mangled)) {
                error_state_add(parser_errors, arg.line, arg.col,
                    "Variable not declared");
                lexer->current = saved_pos;
                return 0;
            }
            vtype = effective_param_default_type(arg.value, symbol_table_get(table, mangled));
            /* Phase 2: untyped unlocked scalar param has no static dtype - use runtime tag */
            if ((g_enclosing_cname ? g_enclosing_cname[0] : 0) && symbol_table_is_param(table, mangled) && !symbol_table_get_locked(table, mangled)) {
                FuncInfo *_efi = find_funcinfo_by_cname(g_enclosing_cname);
                int _is_dyn_param = 1;
                if (_efi) {
                    for (int _pi=0; _pi<_efi->param_count; _pi++) {
                        if (strcmp(_efi->param_names[_pi], arg.value)==0) { if (_efi->has_default[_pi]) _is_dyn_param = 0; break; }
                    }
                }
                {
                    VarType _pt = symbol_table_get(table, mangled);
                    if (_pt == TYPE_ARRAY || _pt == TYPE_OBJECT) _is_dyn_param = 0;
                }
                if (_is_dyn_param) {
                    result->type = TOKEN_STRING;
                    { char *_rt = _ltng_cfmt("\1RT:_ltng_v_typeof(_ltng_vp_%s)", arg.value); free(result->value); result->value = _rt; }
                    result->line = typeof_tok.line; result->col = typeof_tok.col;
                    free(mangled);
                    return 1;
                }
            } else if ((g_enclosing_cname ? g_enclosing_cname[0] : 0) && !symbol_table_get_locked(table, mangled)) {
                VarType _svt = symbol_table_get(table, mangled);
                if (_svt == TYPE_NULL || _svt == TYPE_NUM) {
                    const char *_cn = symbol_table_get_cname(table, mangled);
                    if (_cn && _cn[0]) {
                        result->type = TOKEN_STRING;
                        /* Phase 2: use LtngValue companion tag when available (function-local scalar) */
                        { char *_rt = _ltng_cfmt("\1RT:_ltng_v_typeof(_ltng_vv_%s)", arg.value); free(result->value); result->value = _rt; }
                        result->line = typeof_tok.line; result->col = typeof_tok.col;
                        free(mangled);
                        return 1;
                    }
                }
            }
        } else if (arg.type == TOKEN_STRING) {
            vtype = TYPE_STRING;
        } else if (arg.type == TOKEN_INT_LIT) {
            vtype = TYPE_INT;
        } else if (arg.type == TOKEN_FLOAT_LIT) {
            vtype = TYPE_FLOAT;
        } else if (arg.type == TOKEN_CHAR) {
            vtype = TYPE_STRING;
        } else if (is_bool_value(arg.value)) {
            vtype = TYPE_BOOL;
        } else {
            error_state_add(parser_errors, arg.line, arg.col,
                "Expected variable or value inside typeof()");
            lexer->current = saved_pos;
            return 0;
        }

        result->type = TOKEN_STRING;
        { free(result->value); result->value = ltng_strdup(var_type_name(vtype)); }
        result->line = typeof_tok.line;
        result->col = typeof_tok.col;
        return 1;
    }

    /* General expression argument: typeof(expr) */
typeof_general_expr:
    {
        int expr_saved = saved_pos + 2; /* position after typeof and ( */
        lexer->current = expr_saved;
        int err_before = parser_errors ? parser_errors->count : 0;
        char *exprbuf = (char*)malloc(256); int exprbuf_cap256 = 256; if(exprbuf) exprbuf[0]=0;
        VarType etype = collect_expression(lexer, table, &exprbuf, &exprbuf_cap256, 1, 0, NULL, NULL, NULL, NULL);
        Token rclose = lexer_peek(lexer);
        if (rclose.type == TOKEN_RPAREN) {
            lexer_next(lexer); /* consume ) */
            /* Discard errors introduced by speculative typeof arg parse */
            if (parser_errors && parser_errors->count > err_before) parser_errors->count = err_before;
            if (etype == TYPE_NULL || etype == TYPE_STRING) {
                char *_rt = _ltng_cfmt("\1RT:_ltng_typeof_dynamic(%s)", exprbuf ? exprbuf : "\"\"");
                result->type = TOKEN_STRING;
                { free(result->value); result->value = _rt ? _rt : ltng_strdup("string"); }
                result->line = typeof_tok.line;
                result->col = typeof_tok.col;
                return 1;
            }
            result->type = TOKEN_STRING;
            { free(result->value); result->value = ltng_strdup(var_type_name(etype)); }
            result->line = typeof_tok.line;
            result->col = typeof_tok.col;
            return 1;
        }
        if (parser_errors && parser_errors->count > err_before) parser_errors->count = err_before;
    }

    error_state_add(parser_errors, arg.line, arg.col,
        "Expected ')' after typeof argument");
    lexer->current = saved_pos;
    return 0;
}

static void parse_write_multi(Lexer *lexer, SymbolTable *table, Token write_tok) {
    /* parse comma-separated args: write(a, b, c) */
    int argn = 0;
    while (1) {
        Token next = lexer_peek(lexer);
        if (next.type == TOKEN_RPAREN) { lexer_next(lexer); break; }
        if (next.type == TOKEN_EOF || next.type == TOKEN_NEWLINE) {
            error_state_add(parser_errors, write_tok.line, write_tok.col, "Expected ')' after write() arguments");
            return;
        }
        Token _st = lexer_peek(lexer);
        char *expr = (char*)malloc(256); if(expr) expr[0]=0; int cap=256;
        VarType et = collect_expression(lexer, table, &expr, &cap, 1, 1, NULL, NULL, NULL, NULL);
        Token _etok = lexer_peek(lexer);
        if (argn > 0) {
            /* emit space separator as a no-newline literal */
            ASTNode *sp = create_node(NODE_WRITE, "", " ");
            sp->is_expr = 0; sp->is_variable = 0; sp->var_type = TYPE_STRING;
            sp->write_no_nl = 1; sp->write_space = 0;
            emit(sp);
        }
        ASTNode *node = create_node(NODE_WRITE, "", expr);
        node->var_type = et;
        node->is_expr = 1;
        node->write_no_nl = 1;
        node->write_space = 0;
        if (et == TYPE_STRING && expr[0] == '"') {
            /* strip quotes for literal string */
            size_t l = strlen(expr);
            free(node->value);
            if (l >= 2 && expr[l-1] == '"') {
                node->value = (char*)malloc(l-1);
                if (node->value) { memcpy(node->value, expr+1, l-2); node->value[l-2] = 0; }
            } else {
                node->value = ltng_strdup(expr);
            }
            node->is_expr = 0;
            node->is_variable = 0;
        }
        if (node->is_expr) {
            char *_sx = ltng_src_slice(lexer->source, _st.line, _st.col, _etok.line, _etok.col);
            if (_sx) { /* trim */ size_t _n=strlen(_sx); while(_n>0&&(_sx[_n-1]==' '||_sx[_n-1]=='\t'||_sx[_n-1]=='\n'||_sx[_n-1]=='\r'||_sx[_n-1]==',')) _sx[--_n]=0; node->src_expr=_sx; }
        }
        emit(node);
        free(expr);
        argn++;
        Token sep = lexer_peek(lexer);
        if (sep.type == TOKEN_COMMA) { lexer_next(lexer); continue; }
        if (sep.type == TOKEN_RPAREN) { lexer_next(lexer); break; }
        error_state_add(parser_errors, sep.line, sep.col, "Expected ',' or ')' in write()");
        skip_to_newline(lexer); return;
    }
    /* final newline */
    ASTNode *nl = create_node(NODE_WRITE, "", "");
    nl->is_expr = 0; nl->is_variable = 0; nl->var_type = TYPE_STRING;
    nl->write_no_nl = 0; nl->write_space = 0;
    /* emit empty string with newline by using a literal node */
    free(nl->value); nl->value = ltng_strdup("");
    /* but empty literal prints "" + newline; easier emit special */
    /* We'll represent newline-only by a no-content marker: use is_expr=1 with empty? */
    /* Simpler: emit a raw C statement node? not available. */
    /* Use literal "" and let codegen print just newline - adjust codegen. */
    nl->name[0]=0;
    /* mark as newline-only via write_space==-? not possible. use is_default flag */
    nl->is_default = 1; /* special: newline-only */
    emit(nl);
}

void parse_write(Lexer *lexer, SymbolTable *table) {
    Token write_tok = lexer_next(lexer);

    Token lparen = lexer_next(lexer);
    if (lparen.type != TOKEN_LPAREN) {
        error_state_add(parser_errors, write_tok.line, write_tok.col,
            "Expected '(' after 'write'");
        skip_to_newline(lexer);
        return;
    }
    /* multi-arg: detect comma at top level */
    {
        int _ma_depth=0, _ma_comma=0, _ma_j=lexer->current;
        while (_ma_j < lexer->count) {
            TokenType _tt = lexer->tokens[_ma_j].type;
            if (_tt==TOKEN_LPAREN||_tt==TOKEN_LBRACKET||_tt==TOKEN_LBRACE) _ma_depth++;
            else if (_tt==TOKEN_RPAREN) { if(_ma_depth==0) break; _ma_depth--; }
            else if (_tt==TOKEN_RBRACKET||_tt==TOKEN_RBRACE) { if(_ma_depth>0) _ma_depth--; }
            else if (_tt==TOKEN_COMMA && _ma_depth==0) { _ma_comma=1; break; }
            else if (_tt==TOKEN_NEWLINE || _tt==TOKEN_EOF) break;
            _ma_j++;
        }
        if (_ma_comma) { parse_write_multi(lexer, table, write_tok); return; }
    }

    Token first = lexer_peek(lexer);

    /* Check for x.push(y) / x.pop() / x.pop(i) as write argument */
    if (first.type == TOKEN_IDENT && lexer->current + 3 < lexer->count) {
        Token second_tok = lexer->tokens[lexer->current + 1];
        Token third_tok = lexer->tokens[lexer->current + 2];
        Token fourth_tok = lexer->tokens[lexer->current + 3];
        if (second_tok.type == TOKEN_DOT &&
            (third_tok.type == TOKEN_IDENT || token_is_name(third_tok)) &&
            (strcmp(third_tok.value, "push") == 0 || strcmp(third_tok.value, "pop") == 0 ||
             strcmp(third_tok.value, "insert") == 0 || strcmp(third_tok.value, "remove") == 0 ||
             strcmp(third_tok.value, "contains") == 0 || strcmp(third_tok.value, "indexof") == 0 ||
             strcmp(third_tok.value, "sort") == 0 || strcmp(third_tok.value, "reverse") == 0) &&
            fourth_tok.type == TOKEN_LPAREN) {
            char *rm = mangle_name_alloc(first.value);
            if (!symbol_table_has(table, rm)) {
                char *errmsg = _ltng_cfmt("Variable '%s' not declared", first.value);
                error_state_add(parser_errors, first.line, first.col, errmsg ? errmsg : "");
                free(errmsg);
                skip_to_newline(lexer);
                return;
            }
            VarType vt = symbol_table_get(table, rm);
            if (vt != TYPE_ARRAY) {
                char *errmsg = _ltng_cfmt("Variable '%s' is not an array", first.value);
                error_state_add(parser_errors, first.line, first.col, errmsg ? errmsg : "");
                free(errmsg);
                skip_to_newline(lexer);
                return;
            }
            char *arrname = _ltng_cfmt("%s__ah->d", rm);
            char *lenname = _ltng_cfmt("%s__ah->len", rm);
            char *capname = _ltng_cfmt("%s__ah->cap", rm);
            /* Value-consumed context: use general expression parsing so array
               methods operate on a temp copy and do not mutate the original. */
            goto _write_array_method_fallback;
            /* current points to arr; consume arr, ., method, ( */
            lexer_next(lexer); /* consume arr (already peeked as first) */
            lexer_next(lexer); /* consume . */
            lexer_next(lexer); /* consume push/pop */
            lexer_next(lexer); /* consume ( */
            if (strcmp(third_tok.value, "push") == 0) {
                char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                VarType arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line,
                        lexer_peek(lexer).col, "Expected ')' after push argument");
                    skip_to_newline(lexer);
                    return;
                }
                lexer_next(lexer); /* consume pop's ) */
                lexer_next(lexer); /* consume write's ) */
                char *expr = (char*)malloc(256); if(expr) expr[0]=0;
                const char *fmt;
                if (arg_type == TYPE_STRING) {
                    fmt = "%s";
                } else if (arg_type == TYPE_INT) {
                    fmt = "%lld";
                } else if (arg_type == TYPE_FLOAT || arg_type == TYPE_NUM) {
                    fmt = "%g";
                } else {
                    fmt = "%s";
                }
                SNPRINTF_FULL(expr, (int){0},
                    "({ char *__apv = _ltng_ds_fmt(\"%s\", %s); _ltng_arr_push(&%s, &%s, &%s, __apv); char *__r = _ltng_retbuf_fmt(\"%%s\", __apv); free(__apv); __r; })",
                    fmt, arg_expr, arrname, lenname, capname);
                ASTNode *node = create_node(NODE_WRITE, "", expr);
                node->is_variable = 0;
                node->is_expr = 1;
                node->var_type = TYPE_STRING;
                emit(node);
                return;
            } else if (strcmp(third_tok.value, "insert") == 0) {
                char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256; if(idx_expr) idx_expr[0]=0;
                collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                if (lexer_peek(lexer).type != TOKEN_COMMA) {
                    error_state_add(parser_errors, lexer_peek(lexer).line,
                        lexer_peek(lexer).col, "Expected ',' after insert index");
                    skip_to_newline(lexer);
                    return;
                }
                lexer_next(lexer); /* consume , */
                char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                VarType arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line,
                        lexer_peek(lexer).col, "Expected ')' after insert argument");
                    skip_to_newline(lexer);
                    return;
                }
                lexer_next(lexer); /* consume insert's ) */
                lexer_next(lexer); /* consume write's ) */
                char *expr = (char*)malloc(256); if(expr) expr[0]=0;
                const char *fmt;
                if (arg_type == TYPE_STRING) {
                    fmt = "%s";
                } else if (arg_type == TYPE_INT) {
                    fmt = "%lld";
                } else if (arg_type == TYPE_FLOAT || arg_type == TYPE_NUM) {
                    fmt = "%g";
                } else {
                    fmt = "%s";
                }
                SNPRINTF_FULL(expr, (int){0},
                    "({ char *__apv = _ltng_ds_fmt(\"%s\", %s); _ltng_arr_insert(&%s, &%s, &%s, (int)(%s), __apv); char *__r = _ltng_retbuf_fmt(\"%%s\", __apv); free(__apv); __r; })",
                    fmt, arg_expr, arrname, lenname, capname, idx_expr);
                ASTNode *node = create_node(NODE_WRITE, "", expr);
                node->is_variable = 0;
                node->is_expr = 1;
                node->var_type = TYPE_STRING;
                emit(node);
                return;
            } else if (strcmp(third_tok.value, "remove") == 0) {
                char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256; if(idx_expr) idx_expr[0]=0;
                collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line,
                        lexer_peek(lexer).col, "Expected ')' after remove index");
                    skip_to_newline(lexer);
                    return;
                }
                lexer_next(lexer); /* consume remove's ) */
                lexer_next(lexer); /* consume write's ) */
                char *expr = (char*)malloc(256); if(expr) expr[0]=0;
                SNPRINTF_FULL(expr, (int){0},
                    "({ char *__r = _ltng_arr_pop_index(%s, &%s, (int)(%s)); __r; })",
                    arrname, lenname, idx_expr);
                ASTNode *node = create_node(NODE_WRITE, "", expr);
                node->is_variable = 0;
                node->is_expr = 1;
                node->var_type = TYPE_STRING;
                emit(node);
                return;
            } else if (strcmp(third_tok.value, "contains") == 0) {
                char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                VarType arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line,
                        lexer_peek(lexer).col, "Expected ')' after contains argument");
                    skip_to_newline(lexer);
                    return;
                }
                lexer_next(lexer); /* consume contains's ) */
                lexer_next(lexer); /* consume write's ) */
                char *expr = (char*)malloc(256); if(expr) expr[0]=0;
                if (arg_type == TYPE_INT) {
                    SNPRINTF_FULL(expr, (int){0},
                        "({ char *__cv = _ltng_ds_fmt(\"%%lld\", (long long)(%s)); char *__r = _ltng_retbuf_fmt(\"%%s\", _ltng_arr_contains(%s, %s, __cv) ? \"true\" : \"false\"); free(__cv); __r; })",
                        arg_expr, arrname, lenname);
                } else if (arg_type == TYPE_FLOAT || arg_type == TYPE_NUM) {
                    SNPRINTF_FULL(expr, (int){0},
                        "({ char *__cv = _ltng_ds_fmt(\"%%g\", (double)(%s)); char *__r = _ltng_retbuf_fmt(\"%%s\", _ltng_arr_contains(%s, %s, __cv) ? \"true\" : \"false\"); free(__cv); __r; })",
                        arg_expr, arrname, lenname);
                } else {
                    SNPRINTF_FULL(expr, (int){0},
                        "({ char *__cv = _ltng_ds_fmt(\"%%s\", %s); char *__r = _ltng_retbuf_fmt(\"%%s\", _ltng_arr_contains(%s, %s, __cv) ? \"true\" : \"false\"); free(__cv); __r; })",
                        arg_expr, arrname, lenname);
                }
                ASTNode *node = create_node(NODE_WRITE, "", expr);
                node->is_variable = 0;
                node->is_expr = 1;
                node->var_type = TYPE_STRING;
                emit(node);
                return;
            } else if (strcmp(third_tok.value, "indexof") == 0) {
                char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                VarType arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line,
                        lexer_peek(lexer).col, "Expected ')' after indexof argument");
                    skip_to_newline(lexer);
                    return;
                }
                lexer_next(lexer); /* consume indexof's ) */
                lexer_next(lexer); /* consume write's ) */
                char *expr = (char*)malloc(256); if(expr) expr[0]=0;
                if (arg_type == TYPE_INT) {
                    SNPRINTF_FULL(expr, (int){0},
                        "({ char *__iv = _ltng_ds_fmt(\"%%lld\", (long long)(%s)); char *__r = _ltng_retbuf_fmt(\"%%d\", _ltng_arr_indexof(%s, %s, __iv)); free(__iv); __r; })",
                        arg_expr, arrname, lenname);
                } else if (arg_type == TYPE_FLOAT || arg_type == TYPE_NUM) {
                    SNPRINTF_FULL(expr, (int){0},
                        "({ char *__iv = _ltng_ds_fmt(\"%%g\", (double)(%s)); char *__r = _ltng_retbuf_fmt(\"%%d\", _ltng_arr_indexof(%s, %s, __iv)); free(__iv); __r; })",
                        arg_expr, arrname, lenname);
                } else {
                    SNPRINTF_FULL(expr, (int){0},
                        "({ char *__iv = _ltng_ds_fmt(\"%%s\", %s); char *__r = _ltng_retbuf_fmt(\"%%d\", _ltng_arr_indexof(%s, %s, __iv)); free(__iv); __r; })",
                        arg_expr, arrname, lenname);
                }
                ASTNode *node = create_node(NODE_WRITE, "", expr);
                node->is_variable = 0;
                node->is_expr = 1;
                node->var_type = TYPE_STRING;
                emit(node);
                return;
            } else if (strcmp(third_tok.value, "sort") == 0 || strcmp(third_tok.value, "reverse") == 0) {
                /* sort()/reverse() in write arg, with chaining support */
                int chain_ops_cap = 4096;
                char *chain_ops = (char*)malloc(chain_ops_cap);
                if(!chain_ops){ skip_to_newline(lexer); return; }
                chain_ops[0] = 0;
                int cop = 0;
                Token cmname = third_tok;
                for (;;) {
                    if (strcmp(cmname.value, "sort") == 0) {
                        if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                            error_state_add(parser_errors, lexer_peek(lexer).line,
                                lexer_peek(lexer).col, "Expected ')' after sort");
                            free(chain_ops); skip_to_newline(lexer); return;
                        }
                        lexer_next(lexer); /* consume ) */
                        STMT_APPEND(chain_ops, chain_ops_cap, cop, "_ltng_arr_sort(%s, %s); ", arrname, lenname);
                    } else if (strcmp(cmname.value, "reverse") == 0) {
                        if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                            error_state_add(parser_errors, lexer_peek(lexer).line,
                                lexer_peek(lexer).col, "Expected ')' after reverse");
                            free(chain_ops); skip_to_newline(lexer); return;
                        }
                        lexer_next(lexer); /* consume ) */
                        STMT_APPEND(chain_ops, chain_ops_cap, cop, "_ltng_arr_reverse(%s, %s); ", arrname, lenname);
                    } else {
                        break;
                    }
                    /* chain: .method() on same array */
                    if (lexer_peek(lexer).type == TOKEN_DOT) {
                        int saved_c = lexer->current;
                        lexer_next(lexer); /* . */
                        Token nm = lexer_peek(lexer);
                        if ((nm.type == TOKEN_IDENT || token_is_name(nm)) &&
                            (strcmp(nm.value, "sort") == 0 || strcmp(nm.value, "reverse") == 0)) {
                            lexer_next(lexer); /* name */
                            if (lexer_peek(lexer).type == TOKEN_LPAREN) {
                                lexer_next(lexer); /* ( */
                                cmname = nm;
                                continue;
                            }
                        }
                        lexer->current = saved_c;
                    }
                    break;
                }
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line,
                        lexer_peek(lexer).col, "Expected ')' after write argument");
                    free(chain_ops); skip_to_newline(lexer); return;
                }
                lexer_next(lexer); /* consume write's ) */
                char *expr = (char*)malloc(256*2+1); if(expr) expr[0]=0;
                SNPRINTF_FULL(expr, (int){0},
                    "({ %s_ltng_retbuf_fmt(\"true\"); })",
                    chain_ops);
                ASTNode *node = create_node(NODE_WRITE, "", expr);
                node->is_variable = 0;
                node->is_expr = 1;
                node->var_type = TYPE_STRING;
                emit(node);
                free(chain_ops);
                return;
            } else if (strcmp(third_tok.value, "pop") == 0) {
                /* pop() or pop(index) */
                if (lexer_peek(lexer).type == TOKEN_RPAREN) {
                    /* pop() - no args */
                    lexer_next(lexer); /* consume pop's ) */
                    lexer_next(lexer); /* consume write's ) */
                    char *expr = (char*)malloc(256); if(expr) expr[0]=0;
                    SNPRINTF_FULL(expr, (int){0},
                        "({ char *__r = _ltng_arr_pop(%s, &%s); __r; })",
                        arrname, lenname);
                    ASTNode *node = create_node(NODE_WRITE, "", expr);
                    node->is_variable = 0;
                    node->is_expr = 1;
                    node->var_type = TYPE_STRING;
                    emit(node);
                    return;
                } else {
                    /* pop(index) */
                    char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256; if(idx_expr) idx_expr[0]=0;
                    collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                        error_state_add(parser_errors, lexer_peek(lexer).line,
                            lexer_peek(lexer).col, "Expected ')' after pop index");
                        skip_to_newline(lexer);
                        return;
                    }
                    lexer_next(lexer); /* consume pop index's ) */
                    lexer_next(lexer); /* consume write's ) */
                    char *expr = (char*)malloc(256); if(expr) expr[0]=0;
                    SNPRINTF_FULL(expr, (int){0},
                        "({ char *__r = _ltng_arr_pop_index(%s, &%s, (int)(%s)); __r; })",
                        arrname, lenname, idx_expr);
                    ASTNode *node = create_node(NODE_WRITE, "", expr);
                    node->is_variable = 0;
                    node->is_expr = 1;
                    node->var_type = TYPE_STRING;
                    emit(node);
                    return;
                }
            }
        }
    _write_array_method_fallback: ;
    }

    /* Direct callable call as sole write argument: write(f(x)), write(f(x)(y)) */
    if (first.type == TOKEN_IDENT) {
        Token second_tok = lexer->tokens[lexer->current + 1];
        if (second_tok.type == TOKEN_LPAREN && is_callable_ident(table, first.value) &&
            !is_type_conversion(first.value)) {
            int saved_call = lexer->current;
            Token fname = lexer_next(lexer);
            lexer_next(lexer); /* consume ( */
            ASTNode *call = parse_call_node(lexer, table, fname.value, fname.line, fname.col, NULL);
            char *cexpr = (char*)malloc(256); if(cexpr) cexpr[0]=0; int cexpr_cap = 256;
            build_call_cexpr(call, &cexpr, &cexpr_cap, table);
            int chained = 0;
            while (lexer_peek(lexer).type == TOKEN_LPAREN) {
                chained = 1;
                int cline = lexer_peek(lexer).line, ccol = lexer_peek(lexer).col;
                lexer_next(lexer); /* consume ( */
                ASTNode *args = NULL, *last = NULL;
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    while (1) {
                        char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                        VarType at = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                        ASTNode *an = create_node(NODE_PARAM, "", arg_expr);
                        an->var_type = at; an->is_expr = 1;
                        an->v_sl=g_expr_sl; an->v_sc=g_expr_sc; an->v_el=g_expr_el; an->v_ec=g_expr_ec;
                        if (!args) args = last = an; else { last->next = an; last = an; }
                        Token sep = lexer_peek(lexer);
                        if (sep.type == TOKEN_COMMA) { lexer_next(lexer); continue; }
                        break;
                    }
                }
                if (lexer_peek(lexer).type != TOKEN_RPAREN) { lexer->current = saved_call; goto _write_call_fallback; }
                lexer_next(lexer); /* consume ) */
                int argc = 0; for (ASTNode *a = args; a; a = a->next) argc++;
                char *next_expr = (char*)malloc(256); if(next_expr) next_expr[0]=0; int next_expr_cap = 256; int p = 0;
                static int _wcid = 0; int cid = _wcid++;
                STMT_APPEND(next_expr, next_expr_cap, p, "({ char *__ct%d=_ltng_ds_fmt(\"%%s\",%s); const char *__ctr%d=_ltng_v_cstr(__ltng_call_indirect(__ct%d,_ltng_v_null(),%d,%d,%d",
                    cid,cexpr,cid,cid,cline>0?cline:1,ccol>0?ccol:1,argc);
                /* p grown dynamically */
                for (ASTNode *a = args; a ; a = a->next) {
                    if (a->var_type == TYPE_STRING && a->value[0] == '"' && strstr(a->value, "{(") != NULL) {
                        STMT_APPEND(next_expr, next_expr_cap, p, ", ");
                        append_arg_expr(&next_expr, &p, &next_expr_cap, a, 0, table);
                    }
                    else if (a->var_type == TYPE_STRING && a->value[0] == '"') STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
                    else if (a->is_variable && a->value[0] != '\0') STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
                    else if ((a->var_type == TYPE_STRING || a->var_type == TYPE_OBJECT) && a->value[0] != '\0') STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
                    else if (a->value[0] == '\0') STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(\"\")");
                    else if (a->var_type == TYPE_INT) STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_int((long long)(%s))", a->value);
                    else if (a->var_type == TYPE_FLOAT) STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_float((double)(%s))", a->value);
                    else STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_num((double)(%s))", a->value);
                    /* p grown dynamically */
                }
                STMT_APPEND(next_expr, next_expr_cap, p, ")); free(__ct%d); __ctr%d; })", cid, cid);
                if (p < next_expr_cap) next_expr[p] = 0;
                if (p >= next_expr_cap) {
                    error_state_add(parser_errors, cline, ccol, "Chained call expression too deep/complex");
                    lexer->current = saved_call; goto _write_call_fallback;
                }
                SNPRINTF_FULL(cexpr, (int){0}, "%s", next_expr);
            }
            if (lexer_peek(lexer).type == TOKEN_RPAREN) {
                lexer_next(lexer); /* consume write's ) */
                VarType _wct = chained ? TYPE_STRING : infer_call_result_type(call);
                if (_wct == TYPE_ARRAY) {
                    char *_fmt = (char*)malloc(256); if(_fmt) _fmt[0]=0;
                    SNPRINTF_FULL(_fmt, (int){0},
                        "({ _ltng_ah *__ah=_ltng_ah_unbox(%s); char *__r=_ltng_ds_new(\"\"); if(__ah){ for(int _i=0;_i<__ah->len;_i++){ if(_i) _ltng_ds_append(&__r,\", \"); _ltng_ds_append(&__r,_ltng_v_cstr(__ah->d[_i])); } _ltng_ah_free(__ah); } _ltng_arena_push(__r); })",
                        cexpr);
                    SNPRINTF_FULL(cexpr, (int){0}, "%s", _fmt);
                }
                ASTNode *node = create_node(NODE_WRITE, "", cexpr);
                node->is_variable = 0;
                node->is_expr = 1;
                node->var_type = TYPE_STRING;
                emit(node);
                return;
            }
            /* not a sole call (e.g. f(x) + 1) - backtrack and let expression parsing handle it */
            lexer->current = saved_call;
        }
    _write_call_fallback: ;
    }

    Token second = lexer->tokens[lexer->current + 1];
    int is_conv_call = (first.type == TOKEN_IDENT && is_type_conversion(first.value) &&
                        second.type == TOKEN_LPAREN);

    /* Simple array element access as sole write argument: write(arr[i]) / write(arr[i][j])
       Preserve raw string value for OOB compatibility (empty string) and exact element text. */
    if (first.type == TOKEN_IDENT && second.type == TOKEN_LBRACKET) {
        char *rm_arr = mangle_name_alloc(first.value);
        if (symbol_table_has(table, rm_arr) && symbol_table_get(table, rm_arr) == TYPE_ARRAY) {
            int saved_a = lexer->current;
            Token arrtok = lexer_next(lexer); /* consume arr ident */
            (void)arrtok;
            int idx_cap_w = 4, idx_n_w = 0;
            char **idx_exprs_w = (char**)malloc(idx_cap_w * sizeof(char*));
            int ok_w = idx_exprs_w != NULL;
            while (ok_w && lexer_peek(lexer).type == TOKEN_LBRACKET) {
                lexer_next(lexer); /* [ */
                if (idx_n_w >= idx_cap_w) {
                    int nc = idx_cap_w * 2;
                    char **nb = (char**)realloc(idx_exprs_w, nc * sizeof(char*));
                    if (!nb) { ok_w = 0; break; }
                    idx_exprs_w = nb; idx_cap_w = nc;
                }
                idx_exprs_w[idx_n_w] = (char*)malloc(256);
                if (!idx_exprs_w[idx_n_w]) { ok_w = 0; break; }
                idx_exprs_w[idx_n_w][0] = 0;
                {
                    Token _ip = lexer_peek(lexer);
                    if (_ip.type == TOKEN_STRING || _ip.type == TOKEN_CHAR ||
                        (_ip.type == TOKEN_IDENT && (strcmp(_ip.value, "true")==0 || strcmp(_ip.value, "false")==0 || strcmp(_ip.value, "null")==0))) {
                        error_state_add(parser_errors, _ip.line, _ip.col, "Array index must be numeric");
                    } else if (_ip.type == TOKEN_IDENT) {
                        Token _nxt_idx = (lexer->current + 1 < lexer->count) ? lexer->tokens[lexer->current + 1] : _ip;
                        if (_nxt_idx.type == TOKEN_RBRACKET) {
                            char *_im = mangle_name_alloc(_ip.value);
                            VarType _ivt = symbol_table_get(table, _im);
                            int _ilk = symbol_table_get_locked(table, _im);
                            free(_im);
                            if (_ilk && _ivt != TYPE_INT && _ivt != TYPE_FLOAT && _ivt != TYPE_NUM) {
                                error_state_add(parser_errors, _ip.line, _ip.col, "Array index must be numeric");
                            }
                        }
                    }
                }
                int _idx_tw_cap256 = 256; VarType _idx_tw = collect_expression(lexer, table, &idx_exprs_w[idx_n_w], &_idx_tw_cap256, 1, 0, NULL, NULL, NULL, NULL);
                if (_idx_tw == TYPE_ARRAY) {
                    Token _rb2 = lexer_peek(lexer);
                    error_state_add(parser_errors, _rb2.line, _rb2.col, "Array index must be numeric");
                }
                Token rb = lexer_peek(lexer);
                if (rb.type != TOKEN_RBRACKET) { ok_w = 0; break; }
                lexer_next(lexer); /* ] */
                idx_n_w++;
            }
            if (ok_w && idx_n_w > 0 && lexer_peek(lexer).type == TOKEN_RPAREN) {
                lexer_next(lexer); /* consume write's ) */
                char *arrname_w = _ltng_cfmt("%s__ah->d", rm_arr);
                char *lenname_w = _ltng_cfmt("%s__ah->len", rm_arr);
                int *dims_w = NULL; int dimc_w = 0;
                int have_dims_w = symbol_table_get_array_dims(table, rm_arr, &dims_w, &dimc_w);
                /* For 1D or matching dims, emit _ltng_arr_get; for unknown dims treat as 1D */
                int edim = (have_dims_w && dimc_w > 0) ? dimc_w : 1;
                if (idx_n_w == edim) {
                    char *expr = malloc(256);
                    if (!expr) { for(int _ix=0;_ix<idx_n_w;_ix++) free(idx_exprs_w[_ix]); free(idx_exprs_w); lexer->current = saved_a; goto _write_array_fallback; }
                    int p = 0;
                    int esz = 256;
                    #define WAPP(...) STMT_APPEND(expr, esz, p, __VA_ARGS__)
                    WAPP("({ ");
                    for (int d = 0; d < idx_n_w; d++) {
                        if (dimc_w == 1) {
                            WAPP("int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%s); if (__i%d < 0 || __i%d >= %s) __i%d = %s; ", d, idx_exprs_w[d], d, d, d, d, d, lenname_w, d, d, lenname_w, d, lenname_w);
                        } else if (have_dims_w && dims_w && d < dimc_w) {
                            WAPP("int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%d); ", d, idx_exprs_w[d], d, d, d, d, d, dims_w[d]);
                        } else {
                            WAPP("int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%s); ", d, idx_exprs_w[d], d, d, d, d, d, lenname_w);
                        }
                    }
                    WAPP("int __idx = __i0");
                    for (int d = 1; d < idx_n_w; d++) {
                        if (have_dims_w && dims_w && d < dimc_w)
                            WAPP("; __idx = __idx * %d + __i%d", dims_w[d], d);
                        else
                            WAPP("; __idx = __idx * %s + __i%d", lenname_w, d);
                    }
                    WAPP("; _ltng_arr_get(%s, %s, __idx); })", arrname_w, lenname_w);
                    #undef WAPP
                    expr[esz - 1] = '\0';
                    ASTNode *node = create_node(NODE_WRITE, "", expr);
                    node->is_variable = 0;
                    node->is_expr = 1;
                    node->var_type = TYPE_STRING; /* preserve raw/OOB string behavior */
                    emit(node);
                    free(expr);
                    for(int _ix=0;_ix<idx_n_w;_ix++) free(idx_exprs_w[_ix]);
                    free(idx_exprs_w);
                    return;
                }
                /* fall back to general expression handling for mismatched dims */
                for(int _ix=0;_ix<idx_n_w;_ix++) free(idx_exprs_w[_ix]);
                free(idx_exprs_w);
                lexer->current = saved_a;
                goto _write_array_fallback;
            }
            if (idx_exprs_w) { for(int _ix=0;_ix<idx_n_w;_ix++) free(idx_exprs_w[_ix]); free(idx_exprs_w); }
            _write_array_fallback:
            lexer->current = saved_a;
        }
    }

    if (first.type == TOKEN_LBRACKET || first.type == TOKEN_LBRACE ||
        first.type == TOKEN_LPAREN || first.type == TOKEN_MINUS || first.type == TOKEN_BANG ||
        first.type == TOKEN_PLUS_PLUS || first.type == TOKEN_MINUS_MINUS ||
        has_operator_ahead(lexer) || is_conv_call ||
        (first.type == TOKEN_IDENT && second.type == TOKEN_DOT) ||
        (first.type == TOKEN_IDENT && second.type == TOKEN_LPAREN && is_callable_ident(table, first.value))) {
        char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
        VarType expr_type = collect_expression(lexer, table, &expr, &expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
        int esl=g_expr_sl,esc=g_expr_sc,eel=g_expr_el,eec=g_expr_ec;

        Token rparen = lexer_next(lexer);
        if (rparen.type != TOKEN_RPAREN) {
            error_state_add(parser_errors, write_tok.line, write_tok.col,
                "Expected ')' after write argument");
            skip_to_newline(lexer);
            return;
        }

        ASTNode *node = create_node(NODE_WRITE, "", expr);
        node->v_sl=esl; node->v_sc=esc; node->v_el=eel; node->v_ec=eec;
        node->is_variable = 0;
        node->is_expr = 1;
        node->var_type = expr_type;
        emit(node);
        return;
    }

    Token arg = lexer_next(lexer);

    ASTNode *node;

    Token typeof_val = {0};
    if (arg.type == TOKEN_IDENT && strcmp(arg.value, "typeof") == 0) {
        lexer->current--;
        if (try_parse_typeof(lexer, table, &typeof_val)) {
            arg = typeof_val;
            if (arg.type == TOKEN_STRING && arg.value && strncmp(arg.value, "\1RT:", 4) == 0) {
                node = create_node(NODE_WRITE, "", arg.value + 4);
                node->is_variable = 0;
                node->is_expr = 1;
                node->var_type = TYPE_STRING;
                emit(node);
                Token close = lexer_next(lexer);
                if (close.type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, write_tok.line, write_tok.col,
                        "Expected ')' after write() argument");
                }
                return;
            }
        }
    }

        if (arg.type == TOKEN_STRING || arg.type == TOKEN_CHAR) {
        node = create_node(NODE_WRITE, "", arg.value);
        node->is_variable = 0;
        if (arg.type == TOKEN_CHAR) node->var_type = TYPE_STRING;
        if (arg.type == TOKEN_STRING) {
            int resolved_cap = 256; char *resolved = (char*)malloc(resolved_cap); if(resolved) resolved[0]=0;
            int rlen = 0;
            for (const char *sp = arg.value; *sp; sp++) {
                if (*sp == '$' && sp[1] == '[') {
                    const char *vstart = sp + 2;
                    sp += 2;
                    int ibd = 0;
                    while (*sp) {
                        if (*sp == '[') ibd++;
                        else if (*sp == ']') { if (ibd == 0) break; ibd--; }
                        sp++;
                    }
                    if (*sp == ']') {
                        int vlen = (int)(sp - vstart);
                        char *vname = (char*)malloc((size_t)vlen + 1); if(vname){ memcpy(vname, vstart, vlen); vname[vlen]='\0'; }
                        int skip_check = 0;
                        if (resolve_typeof_interpolation(vname, table, arg.line, arg.col, &resolved, &rlen, &resolved_cap)) {
                            skip_check = 1;
                        }
                        if (!skip_check) {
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
                                    error_state_add(parser_errors, arg.line, arg.col, errmsg ? errmsg : "");
                                    free(errmsg);
                                }
                            } else {
                                int check_cap = 256;
                                char *check = (char*)malloc(check_cap); if(check) check[0]=0;
                                parse_expression_from_string(vname, table, &check, &check_cap);
                            }
                            int voff = (int)(vstart - 2 - arg.value);
                            int vtotal = (int)(sp - (vstart - 2) + 1);
                            for (int ci = voff; ci < voff + vtotal ; ci++) {
                                if (rlen+1 >= resolved_cap) { int nc=resolved_cap*2; char *nr=(char*)realloc(resolved,nc); if(nr){resolved=nr;resolved_cap=nc;} }
                                if (rlen < resolved_cap-1) resolved[rlen++] = arg.value[ci];
                            }
                        }
                    } else {
                        if (rlen + 3 >= resolved_cap) { int nc=resolved_cap*2; char *nr=(char*)realloc(resolved,nc); if(nr){resolved=nr;resolved_cap=nc;} }
                        if (rlen + 2 < resolved_cap) { resolved[rlen++] = '$'; resolved[rlen++] = '['; }
                    }
                } else {
                    if (rlen+1 >= resolved_cap) { int nc=resolved_cap*2; char *nr=(char*)realloc(resolved,nc); if(nr){resolved=nr;resolved_cap=nc;} }
                    if (rlen < resolved_cap-1) resolved[rlen++] = *sp;
                }
            }
            resolved[rlen] = '\0';
            { free(node->value); node->value = ltng_strdup(resolved); }
        }
    } else if (arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT) {
        node = create_node(NODE_WRITE, "", arg.value);
        node->is_variable = 0;
    } else if (arg.type == TOKEN_IDENT || token_is_name(arg)) {
        if (is_bool_value(arg.value)) {
            node = create_node(NODE_WRITE, "", bool_to_str(arg.value));
            node->is_variable = 0;
            node->var_type = TYPE_STRING;
        } else if (strcmp(arg.value, "islocked") == 0 && lexer_peek(lexer).type == TOKEN_LPAREN) {
            lexer_next(lexer); /* ( */
            Token ilarg = lexer_next(lexer);
            if (!(ilarg.type == TOKEN_IDENT || token_is_name(ilarg))) {
                error_state_add(parser_errors, ilarg.line, ilarg.col, "Expected variable name in islocked()");
                skip_to_newline(lexer);
                return;
            }
            Token ilclose = lexer_next(lexer);
            if (ilclose.type != TOKEN_RPAREN) {
                error_state_add(parser_errors, ilclose.line, ilclose.col, "Expected ')' after islocked argument");
                skip_to_newline(lexer);
                return;
            }
            char *rm = mangle_name_alloc(ilarg.value);
            if (!symbol_table_has(table, rm)) {
                char *errmsg = _ltng_cfmt("Variable '%s' not declared", ilarg.value);
                error_state_add(parser_errors, ilarg.line, ilarg.col, errmsg ? errmsg : "");
                free(errmsg);
                free(rm);
                skip_to_newline(lexer);
                return;
            }
            int locked = symbol_table_get_locked(table, rm);
            free(rm);
            node = create_node(NODE_WRITE, "", locked ? "true" : "false");
            node->is_variable = 0;
            node->var_type = TYPE_STRING;
        } else if (is_callable_ident(table, arg.value) && lexer_peek(lexer).type == TOKEN_LPAREN) {
            /* write(func(...)) */
            lexer_next(lexer); /* consume ( */
            ASTNode *call = parse_call_node(lexer, table, arg.value, arg.line, arg.col, NULL);
            char *cexpr = (char*)malloc(256); if(cexpr) cexpr[0]=0; int cexpr_cap = 256;
            build_call_cexpr(call, &cexpr, &cexpr_cap, table);
            node = create_node(NODE_WRITE, "", cexpr);
            node->is_variable = 0;
            node->is_expr = 1;
            node->var_type = TYPE_STRING;
        } else if (lexer_peek(lexer).type == TOKEN_DOT) {
            int saved_m = lexer->current;
            lexer_next(lexer); /* dot */
            Token mname = lexer_next(lexer);
            if ((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                lexer_peek(lexer).type == TOKEN_LPAREN &&
                is_function_name_scoped(table, mname.value)) {
                /* method call: receiver.method(args) */
                lexer_next(lexer); /* ( */
                ASTNode *recv = make_receiver_arg(table, arg);
                ASTNode *call = parse_call_node(lexer, table, mname.value, mname.line, mname.col, recv);
                if (call->is_base_assign) {
                    /* Value-consumed context (write arg): keep receiver intact, use return value */
                    call->is_base_assign = 0;
                }
                char *cexpr = (char*)malloc(256); if(cexpr) cexpr[0]=0; int cexpr_cap = 256;
                build_call_cexpr(call, &cexpr, &cexpr_cap, table);
                node = create_node(NODE_WRITE, "", cexpr);
                node->is_variable = 0;
                node->is_expr = 1;
                node->var_type = TYPE_STRING;
            } else if (mname.type == TOKEN_IDENT || token_is_name(mname)) {
                /* property access: obj.field, or array .length */
                char *mwname = mangle_name_alloc(arg.value);
                if (!symbol_table_has(table, mwname)) {
                    error_state_add(parser_errors, arg.line, arg.col,
                        "Variable not declared");
                    skip_to_newline(lexer);
                    return;
                }
                const char *cwname = symbol_table_get_cname(table, mwname);
                VarType avt = symbol_table_get(table, mwname);
                /* Array .length property */
                if (avt == TYPE_ARRAY && strcmp(mname.value, "length") == 0) {
                    char *lenname = _ltng_cfmt("%s__ah->len", cwname);
                    node = create_node(NODE_WRITE, "", (char *)lenname);
                    node->is_variable = 0;
                    node->is_expr = 1;
                    node->var_type = TYPE_INT;
                } else {
                    char *fv = obj_resolve_field_alloc(cwname, mname.value);
                    node = create_node(NODE_WRITE, fv ? fv : "", "");
                    node->is_variable = 1;
                    node->var_type = TYPE_STRING; /* fields stored as strings */
                    free(fv);
                }
            } else {
                lexer->current = saved_m;
                char *mwname = mangle_name_alloc(arg.value);
                if (!symbol_table_has(table, mwname)) {
                    error_state_add(parser_errors, arg.line, arg.col,
                        "Variable not declared");
                    skip_to_newline(lexer);
                    return;
                }
                const char *cwname = symbol_table_get_cname(table, mwname);
                node = create_node(NODE_WRITE, cwname, "");
                node->is_variable = 1;
                node->var_type = symbol_table_get(table, mwname);
            }
        } else {
            char *mwname = mangle_name_alloc(arg.value);
            if (!symbol_table_has(table, mwname)) {
                error_state_add(parser_errors, arg.line, arg.col,
                    "Variable not declared");
                skip_to_newline(lexer);
                return;
            }
            const char *cwname = symbol_table_get_cname(table, mwname);
            node = create_node(NODE_WRITE, cwname, "");
            node->is_variable = 1;
            node->var_type = symbol_table_get(table, mwname);
        }
    } else if (arg.type == TOKEN_LBRACKET) {
        fprintf(stderr, "DEBUG: write arg type=%d val=%s\n", arg.type, arg.value ? arg.value : "?");
        lexer_next(lexer); /* consume [ */
        static int _w_arr = 0; _w_arr++;
        char *tmpname = _ltng_cfmt("__w_arr_%d", _w_arr);
        char *tmpm = mangle_name_alloc(tmpname);
        free(tmpname);
        ASTNode *arr = create_node(NODE_ARRAY_LIT, tmpm, "");
        if (!parse_array_literal(lexer, table, arr)) {
            error_state_add(parser_errors, arg.line, arg.col, "Invalid array literal in write()");
            free(tmpm);
            skip_to_newline(lexer);
            return;
        }
        symbol_table_add(table, tmpm, TYPE_ARRAY);
        symbol_table_set_array_dims(table, tmpm, arr->array_dim_count, arr->array_dims);
        symbol_table_set_array_elem_type(table, tmpm, arr->array_elem_type); symbol_table_set_array_allowed_types(table, tmpm, arr->array_allowed_types);
        const char *cname = symbol_table_get_cname(table, tmpm);
        ASTNode *letn = create_node(NODE_LET, cname, arr->value);
        letn->var_type = TYPE_ARRAY;
        letn->array_dim_count = arr->array_dim_count;
        letn->array_dims = malloc(arr->array_dim_count * sizeof(int));
        for (int d = 0; d < arr->array_dim_count; d++) letn->array_dims[d] = arr->array_dims[d];
        letn->array_elem_count = arr->array_elem_count;
        letn->array_elem_type = arr->array_elem_type; letn->array_allowed_types = arr->array_allowed_types;
        letn->is_expr = 0;
        emit(letn);
        node = create_node(NODE_WRITE, cname, "");
        node->is_variable = 1;
        node->var_type = TYPE_ARRAY;
        free(tmpm);
    } else {
        error_state_add(parser_errors, arg.line, arg.col,
            "Expected string, char, number, or variable in write()");
        skip_to_newline(lexer);
        return;
    }

    Token rparen = lexer_next(lexer);
    if (rparen.type != TOKEN_RPAREN) {
        error_state_add(parser_errors, arg.line, arg.col,
            "Expected ')' after write argument");
        skip_to_newline(lexer);
        return;
    }

    emit(node);
}

void parse_read(Lexer *lexer, SymbolTable *table) {
    Token read_tok = lexer_next(lexer);

    Token lparen = lexer_next(lexer);
    if (lparen.type != TOKEN_LPAREN) {
        error_state_add(parser_errors, read_tok.line, read_tok.col,
            "Expected '(' after 'read'");
        skip_to_newline(lexer);
        return;
    }

    Token arg = lexer_next(lexer);
    if (!token_is_name(arg)) {
        error_state_add(parser_errors, arg.line, arg.col,
            "Expected variable name in read()");
        skip_to_newline(lexer);
        return;
    }

    char *mangled = mangle_name_alloc(arg.value);
    if (!symbol_table_has(table, mangled)) {
        /* auto-declare undeclared variable for read() */
        symbol_table_add_local(table, mangled, TYPE_NULL);
        const char *cname = symbol_table_get_cname(table, mangled);
        ASTNode *decl = create_node(NODE_LET, cname, "");
        decl->var_type = TYPE_NULL;
        decl->is_default = 1;
        decl->array_elem_count = 0;
        emit(decl);
    }

    if (symbol_table_is_const(table, mangled)) {
        error_state_add(parser_errors, arg.line, arg.col,
            "Cannot read into constant");
        skip_to_newline(lexer);
        free(mangled);
        return;
    }

    VarType vtype = symbol_table_get(table, mangled);

    /* Read into object type is not supported */
    if (vtype == TYPE_OBJECT) {
        error_state_add(parser_errors, arg.line, arg.col,
            "Cannot read into object variable");
        skip_to_newline(lexer);
        return;
    }

    /* Read sets dtype dynamically: null variable takes the type of input read.
       For null variables, read() reads text so dtype becomes STRING. */
    if (vtype == TYPE_NULL) {
        symbol_table_update(table, mangled, TYPE_STRING);
        vtype = TYPE_STRING;
    }

    Token rparen = lexer_next(lexer);
    if (rparen.type != TOKEN_RPAREN) {
        error_state_add(parser_errors, arg.line, arg.col,
            "Expected ')' after read argument");
        skip_to_newline(lexer);
        return;
    }

    ASTNode *node = create_node(NODE_READ, mangled, "");
    node->var_type = vtype;

    emit(node);
}

/* Try to parse a sole function call RHS: fname(args) with nothing after.
   On success, fills cexpr with the C call expression and returns 1 (tokens consumed).
   On failure, restores lexer and returns 0. */

/* Look up a pre-scanned signature by emitted C name. Used for calls that
   appear before the target function body has been parsed. */
FuncInfo *find_funcinfo_by_cname(const char *cname) {
    for (int i = 0; i < g_func_count; i++) {
        if (strcmp(g_funcs[i].name, cname) == 0) return &g_funcs[i];
    }
    return NULL;
}

static int _ltng_is_plain_ident(const char *s) {
    if (!s || !*s) return 0;
    if (!(isalpha((unsigned char)*s) || *s == '_')) return 0;
    for (const char *p = s; *p; p++) if (!(isalnum((unsigned char)*p) || *p == '_')) return 0;
    return 1;
}
void append_arg_expr(char **outp, int *pos, int *cap, ASTNode *a, int native_array, SymbolTable *table) {
    if (a->var_type == TYPE_ARRAY && a->value[0] != '\0') {
        if (native_array) {
            if (a->is_variable && _ltng_is_plain_ident(a->value))
                STMT_APPEND(*outp, *cap, *pos, "_ltng_v_array(_ltng_ah_new_copy(%s__ah->d, %s__ah->len, %s__ah->cap))", a->value, a->value, a->value);
            else
                STMT_APPEND(*outp, *cap, *pos, "_ltng_v_array(_ltng_ah_unbox(%s))", a->value);
        } else {
            if (a->is_variable && _ltng_is_plain_ident(a->value))
                STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(_ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap))", a->value, a->value, a->value);
            else
                STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(%s)", a->value);
        }
    } else if (a->var_type == TYPE_STRING && a->value[0] == '"') {
        if (table && strstr(a->value, "{(")) {
            size_t _sl = strlen(a->value);
            const char *_raw = a->value; size_t _rl = _sl;
            if (_sl >= 2 && a->value[0] == '"' && a->value[_sl-1] == '"') { _raw = a->value + 1; _rl = _sl - 2; }
            char *_tmp = (char*)malloc(_rl + 1);
            if (_tmp) { memcpy(_tmp, _raw, _rl); _tmp[_rl] = 0; char *_iexpr = ltng_build_interp_expr(_tmp, table); free(_tmp);
                if (_iexpr) { STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(%s)", _iexpr); free(_iexpr); }
                else { STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(%s)", a->value); }
            } else { STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(%s)", a->value); }
        } else {
            STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(%s)", a->value);
        }
    } else if (a->is_variable && a->value[0] != '\0') {
        ObjSchema *_osc = obj_lookup(a->value);
        if (_osc) {
            STMT_APPEND(*outp, *cap, *pos, "({ _ltng_objh *__oh=_ltng_objh_new(%d);", _osc->count);
            for(int _oi=0; _oi<_osc->count; _oi++){
                char *_fv = obj_resolve_field_alloc(a->value, _osc->fields[_oi].name);
                if (_osc->fields[_oi].type == TYPE_OBJECT) {
                    ObjSchema *_sub = obj_lookup(_fv);
                    if (_sub) {
                        STMT_APPEND(*outp, *cap, *pos, " { _ltng_objh *__sh=_ltng_objh_new(%d);", _sub->count);
                        for(int _si=0; _si<_sub->count; _si++){
                            char *_sf = obj_resolve_field_alloc(_fv, _sub->fields[_si].name);
                            STMT_APPEND(*outp, *cap, *pos, " _ltng_objh_set(__sh,\"%s\",%s?%s:\"\");", _sub->fields[_si].name, _sf, _sf);
                            free(_sf);
                        }
                        STMT_APPEND(*outp, *cap, *pos, " char *__sb=_ltng_objh_box(__sh); _ltng_objh_set(__oh,\"%s\",__sb); }", _osc->fields[_oi].name);
                    } else {
                        STMT_APPEND(*outp, *cap, *pos, " _ltng_objh_set(__oh,\"%s\",%s?%s:\"\");", _osc->fields[_oi].name, _fv, _fv);
                    }
                } else {
                    STMT_APPEND(*outp, *cap, *pos, " _ltng_objh_set(__oh,\"%s\",%s?%s:\"\");", _osc->fields[_oi].name, _fv, _fv);
                }
                free(_fv);
            }
            STMT_APPEND(*outp, *cap, *pos, " _ltng_v_from_cstr(_ltng_objh_box(__oh)); })");
        } else {
            STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(%s)", a->value);
        }
    } else if ((a->var_type == TYPE_STRING || a->var_type == TYPE_OBJECT || a->var_type == TYPE_CHAR) && a->value[0] != '\0') {
        if (table && strstr(a->value, "{(")) {
            const char *_raw = a->value; size_t _sl = strlen(a->value); size_t _rl = _sl;
            if (_sl >= 2 && a->value[0] == '"' && a->value[_sl-1] == '"') { _raw = a->value + 1; _rl = _sl - 2; }
            char *_tmp = (char*)malloc(_rl + 1);
            if (_tmp) { memcpy(_tmp, _raw, _rl); _tmp[_rl] = 0; char *_iexpr = ltng_build_interp_expr(_tmp, table); free(_tmp);
                if (_iexpr) { STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(%s)", _iexpr); free(_iexpr); }
                else { STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(%s)", a->value); }
            } else { STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(%s)", a->value); }
        } else {
            STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(%s)", a->value);
        }
    } else if (a->var_type == TYPE_BOOL && a->value[0] != '\0') {
        STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(((%s)?\"true\":\"false\"))", a->value);
    } else if (a->value[0] == '\0') {
        STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(\"\")");
    } else {
        /* Unwrap simple numeric var reads (atof(x)/atoll(x)/(double)atoll(x)) to preserve raw string handles. */
        const char *_v = a->value;
        const char *_inner = NULL;
        if (strncmp(_v, "atof(", 5) == 0) _inner = _v + 5;
        else if (strncmp(_v, "atoll(", 6) == 0) _inner = _v + 6;
        else if (strncmp(_v, "(double)atoll(", 14) == 0) _inner = _v + 14;
        if (_inner) {
            const char *_end = _inner;
            while (*_end && (((*_end>='a'&&*_end<='z')||(*_end>='A'&&*_end<='Z')||(*_end>='0'&&*_end<='9')||*_end=='_'))) _end++;
            if (_end > _inner && *_end == ')' && _end[1] == '\0') {
                STMT_APPEND(*outp, *cap, *pos, "_ltng_v_from_cstr(%.*s)", (int)(_end - _inner), _inner);
            } else if (a->var_type == TYPE_INT) {
                STMT_APPEND(*outp, *cap, *pos, "_ltng_v_int((long long)(%s))", a->value);
            } else if (a->var_type == TYPE_FLOAT) {
                STMT_APPEND(*outp, *cap, *pos, "_ltng_v_float((double)(%s))", a->value);
            } else {
                STMT_APPEND(*outp, *cap, *pos, "_ltng_v_num((double)(%s))", a->value);
            }
        } else if (a->var_type == TYPE_INT) {
            STMT_APPEND(*outp, *cap, *pos, "_ltng_v_int((long long)(%s))", a->value);
        } else if (a->var_type == TYPE_FLOAT) {
            STMT_APPEND(*outp, *cap, *pos, "_ltng_v_float((double)(%s))", a->value);
        } else {
            STMT_APPEND(*outp, *cap, *pos, "_ltng_v_num((double)(%s))", a->value);
        }
    }
}

static int _ltng_call_param_is_array(const char *cname, int idx) {
    ASTNode *fn = find_function_node_by_cname(cname);
    if (fn) {
        int i = 0;
        for (ASTNode *p = fn->params; p; p = p->next, i++) {
            if (i == idx) return p->var_type == TYPE_ARRAY;
        }
        return 0;
    }
    return 0;
}
static int _ltng_call_returns_array(const char *cname) {
    ASTNode *fn = find_function_node_by_cname(cname);
    if (fn) return fn->return_type == TYPE_ARRAY;
    FuncInfo *fi = find_funcinfo_by_cname(cname);
    if (fi) return fi->return_type == TYPE_ARRAY;
    return 0;
}

static void _emit_objh_sync_fields(char **outp, int *pos, int *cap, const char *objh, const char *varname, ObjSchema *sc) {
    for (int _oi = 0; _oi < sc->count; _oi++) {
        char *_fv = obj_resolve_field_alloc((char*)varname, sc->fields[_oi].name);
        if (sc->fields[_oi].type == TYPE_OBJECT) {
            ObjSchema *_sub = obj_lookup(_fv);
            if (_sub) {
                STMT_APPEND(*outp, *cap, *pos, " { _ltng_objh *__sub=_ltng_objh_unbox(_ltng_objh_get(%s,\"%s\")); if(__sub){", objh, sc->fields[_oi].name);
                _emit_objh_sync_fields(outp, pos, cap, "__sub", _fv, _sub);
                STMT_APPEND(*outp, *cap, *pos, " } }");
            } else {
                STMT_APPEND(*outp, *cap, *pos, " _ltng_ds_set(&%s, _ltng_objh_get(%s,\"%s\"));", _fv, objh, sc->fields[_oi].name);
            }
        } else {
            STMT_APPEND(*outp, *cap, *pos, " _ltng_ds_set(&%s, _ltng_objh_get(%s,\"%s\"));", _fv, objh, sc->fields[_oi].name);
        }
        free(_fv);
    }
}

static void _append_schema_objh_snapshot(char **outp, int *pos, int *cap, const char *varname, ObjSchema *sc) {
    STMT_APPEND(*outp, *cap, *pos, "({ _ltng_objh *__oh=_ltng_objh_new(%d);", sc->count);
    for(int _oi=0; _oi<sc->count; _oi++){
        char *_fv = obj_resolve_field_alloc((char*)varname, sc->fields[_oi].name);
        if (sc->fields[_oi].type == TYPE_OBJECT) {
            ObjSchema *_sub = obj_lookup(_fv);
            if (_sub) {
                STMT_APPEND(*outp, *cap, *pos, " { _ltng_objh *__sh=_ltng_objh_new(%d);", _sub->count);
                for(int _si=0; _si<_sub->count; _si++){
                    char *_sf = obj_resolve_field_alloc(_fv, _sub->fields[_si].name);
                    STMT_APPEND(*outp, *cap, *pos, " _ltng_objh_set(__sh,\"%s\",%s?%s:\"\");", _sub->fields[_si].name, _sf, _sf);
                    free(_sf);
                }
                STMT_APPEND(*outp, *cap, *pos, " char *__sb=_ltng_objh_box(__sh); _ltng_objh_set(__oh,\"%s\",__sb); }", sc->fields[_oi].name);
            } else {
                STMT_APPEND(*outp, *cap, *pos, " _ltng_objh_set(__oh,\"%s\",%s?%s:\"\");", sc->fields[_oi].name, _fv, _fv);
            }
        } else {
            STMT_APPEND(*outp, *cap, *pos, " _ltng_objh_set(__oh,\"%s\",%s?%s:\"\");", sc->fields[_oi].name, _fv, _fv);
        }
        free(_fv);
    }
    STMT_APPEND(*outp, *cap, *pos, " _ltng_v_from_cstr(_ltng_objh_box(__oh)); })");
}

static ObjSchema *_call_schema_obj_arg(ASTNode *call, ASTNode *a, int ai) {
    (void)call; (void)ai;
    if(!a->is_variable || !a->value || !a->value[0] || a->value[0]=='"') return NULL;
    return obj_lookup(a->value);
}

void build_call_cexpr(ASTNode *call, char **cexpr, int *cexpr_cap, SymbolTable *table) {
    int cpos = 0;
    int cline = call->line > 0 ? call->line : 1;
    int ccol = call->col > 0 ? call->col : 1;
    if ((*cexpr)[0]) (*cexpr)[0] = 0; /* reset */
    if (strcmp(call->name, "__ltng_indirect") == 0) {
        int argc = 0;
        for (ASTNode *a = call->args; a; a = a->next) argc++;
        STMT_APPEND(*cexpr, *cexpr_cap, cpos, "_ltng_v_cstr(__ltng_call_indirect(%s, _ltng_v_null(), %d, %d, %d", call->for_var, cline, ccol, argc);
        for (ASTNode *a = call->args; a; a = a->next) {
            STMT_APPEND(*cexpr, *cexpr_cap, cpos, ", ");
            append_arg_expr(cexpr, &cpos, cexpr_cap, a, 0, table);
        }
        STMT_APPEND(*cexpr, *cexpr_cap, cpos, "))");
    } else {
        ASTNode *fn = find_function_node_by_cname(call->name);
        int variadic = fn ? fn->is_variadic : 0;
        if (!fn) {
            FuncInfo *fi = find_funcinfo_by_cname(call->name);
            if (fi) variadic = fi->is_variadic;
        }
        if (variadic) {
            int _ret_arr = _ltng_call_returns_array(call->name);
            int restn = 0;
            for (ASTNode *a = call->rest_args; a; a = a->next) restn++;
            STMT_APPEND(*cexpr, *cexpr_cap, cpos,
                "({ int __rn = 0; int __rc = %d; char **__rv = (char**)malloc(sizeof(char*) * (size_t)(__rc > 0 ? __rc : 1));",
                restn > 0 ? restn : 1);
            for (ASTNode *a = call->rest_args; a; a = a->next) {
                STMT_APPEND(*cexpr, *cexpr_cap, cpos,
                    " { char *__av = _ltng_ds_fmt(\"%%s\", _ltng_v_cstr(");
                append_arg_expr(cexpr, &cpos, cexpr_cap, a, 0, table);
                STMT_APPEND(*cexpr, *cexpr_cap, cpos,
                    ")); if(__rn>=__rc){ __rc=__rc*2; __rv=(char**)realloc(__rv,sizeof(char*)*(size_t)__rc); } __rv[__rn++] = __av; }");
            }
            if (_ret_arr)
                STMT_APPEND(*cexpr, *cexpr_cap, cpos,
                    " char *__rr = _ltng_ah_box(_ltng_v_ah(%s(_ltng_v_null(), %d, %d", call->name, cline, ccol);
            else
                STMT_APPEND(*cexpr, *cexpr_cap, cpos,
                    " char *__rr = (char*)_ltng_v_cstr(%s(_ltng_v_null(), %d, %d", call->name, cline, ccol);
            {
                ASTNode *_cfn = find_function_ast_by_name(call->name);
                if (_cfn && _cfn->capture_count > 0) {
                    for (int _ci = 0; _ci < _cfn->capture_count; _ci++)
                        STMT_APPEND(*cexpr, *cexpr_cap, cpos, ", _ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s))", _cfn->captures[_ci]);
                }
            }
            int ai = 0;
            for (ASTNode *a = call->args; a; a = a->next, ai++) {
                STMT_APPEND(*cexpr, *cexpr_cap, cpos, ", ");
                append_arg_expr(cexpr, &cpos, cexpr_cap, a, _ltng_call_param_is_array(call->name, ai), table);
            }
            if (_ret_arr)
                STMT_APPEND(*cexpr, *cexpr_cap, cpos,
                    ", __rn, (const char**)__rv))); for(int _i=0;_i<__rn;_i++) free(__rv[_i]); free(__rv); __rr; })");
            else
                STMT_APPEND(*cexpr, *cexpr_cap, cpos,
                    ", __rn, (const char**)__rv)); for(int _i=0;_i<__rn;_i++) free(__rv[_i]); free(__rv); __rr; })");
        } else {
            int _ret_arr = _ltng_call_returns_array(call->name);
            int _need_sync = 0;
            {
                int _ix = 0; _need_sync = 0;
                for (ASTNode *_a2=call->args; _a2; _a2=_a2->next, _ix++) { if (_call_schema_obj_arg(call, _a2, _ix)) { _need_sync = 1; break; } }
            }
            if (_need_sync) {
                STMT_APPEND(*cexpr, *cexpr_cap, cpos, "({");
                int _ix = 0;
                for (ASTNode *_a2=call->args; _a2; _a2=_a2->next, _ix++) {
                    ObjSchema *_sc2 = _call_schema_obj_arg(call, _a2, _ix);
                    if (_sc2) {
                        STMT_APPEND(*cexpr, *cexpr_cap, cpos, " /*ltngsync:%s*/ _ltng_objh *__os%d=_ltng_objh_unbox(_ltng_v_cstr(", _a2->value, _ix);
                        _append_schema_objh_snapshot(cexpr, &cpos, cexpr_cap, _a2->value, _sc2);
                        STMT_APPEND(*cexpr, *cexpr_cap, cpos, "));");
                    }
                }
                STMT_APPEND(*cexpr, *cexpr_cap, cpos, " LtngValue __cr=%s(_ltng_v_null(), %d, %d", call->name, cline, ccol);
                {
                    ASTNode *_cfn = find_function_ast_by_name(call->name);
                    if (_cfn && _cfn->capture_count > 0) {
                        for (int _ci = 0; _ci < _cfn->capture_count; _ci++)
                            STMT_APPEND(*cexpr, *cexpr_cap, cpos, ", _ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s))", _cfn->captures[_ci]);
                    }
                }
                _ix = 0;
                for (ASTNode *_a2=call->args; _a2; _a2=_a2->next, _ix++) {
                    STMT_APPEND(*cexpr, *cexpr_cap, cpos, ", ");
                    ObjSchema *_sc2 = _call_schema_obj_arg(call, _a2, _ix);
                    if (_sc2)
                        STMT_APPEND(*cexpr, *cexpr_cap, cpos, "_ltng_v_from_cstr(_ltng_objh_box(__os%d))", _ix);
                    else
                        append_arg_expr(cexpr, &cpos, cexpr_cap, _a2, _ltng_call_param_is_array(call->name, _ix), table);
                }
                STMT_APPEND(*cexpr, *cexpr_cap, cpos, ");");
                _ix = 0;
                for (ASTNode *_a2=call->args; _a2; _a2=_a2->next, _ix++) {
                    ObjSchema *_sc2 = _call_schema_obj_arg(call, _a2, _ix);
                    if (_sc2) {
                        char _osn[32]; snprintf(_osn, sizeof(_osn), "__os%d", _ix);
                        _emit_objh_sync_fields(cexpr, &cpos, cexpr_cap, _osn, _a2->value, _sc2);
                    }
                }
                if (_ret_arr)
                    STMT_APPEND(*cexpr, *cexpr_cap, cpos, " _ltng_ah_box(_ltng_v_ah(__cr)); })");
                else
                    STMT_APPEND(*cexpr, *cexpr_cap, cpos, " _ltng_v_cstr(__cr); })");
            } else {
                if (_ret_arr)
                    STMT_APPEND(*cexpr, *cexpr_cap, cpos, "_ltng_ah_box(_ltng_v_ah(%s(_ltng_v_null(), %d, %d", call->name, cline, ccol);
                else
                    STMT_APPEND(*cexpr, *cexpr_cap, cpos, "_ltng_v_cstr(%s(_ltng_v_null(), %d, %d", call->name, cline, ccol);
                {
                    ASTNode *_cfn = find_function_ast_by_name(call->name);
                    if (_cfn && _cfn->capture_count > 0) {
                        for (int _ci = 0; _ci < _cfn->capture_count; _ci++)
                            STMT_APPEND(*cexpr, *cexpr_cap, cpos, ", _ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s))", _cfn->captures[_ci]);
                    }
                }
                int ai = 0;
                for (ASTNode *a = call->args; a; a = a->next, ai++) {
                    STMT_APPEND(*cexpr, *cexpr_cap, cpos, ", ");
                    append_arg_expr(cexpr, &cpos, cexpr_cap, a, _ltng_call_param_is_array(call->name, ai), table);
                }
                if (_ret_arr)
                    STMT_APPEND(*cexpr, *cexpr_cap, cpos, ")))");
                else
                    STMT_APPEND(*cexpr, *cexpr_cap, cpos, "))");
            }
        }
    }
}

int append_immediate_call_chains(Lexer *lexer, SymbolTable *table, char **cexpr, int *cexpr_cap, VarType *out_type) {
    int chained = 0;
    if (out_type) *out_type = TYPE_STRING;
    while (1) {
        if (lexer_peek(lexer).type == TOKEN_LPAREN) {
            chained = 1;
            int cline = lexer_peek(lexer).line, ccol = lexer_peek(lexer).col;
            lexer_next(lexer); /* consume ( */
            ASTNode *args = NULL, *last = NULL;
            if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                while (1) {
                    char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                    VarType at = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                    ASTNode *an = create_node(NODE_PARAM, "", arg_expr);
                    an->var_type = at; an->is_expr = 1;
                    an->v_sl = g_expr_sl; an->v_sc = g_expr_sc; an->v_el = g_expr_el; an->v_ec = g_expr_ec;
                    if (!args) args = last = an; else { last->next = an; last = an; }
                    Token sep = lexer_peek(lexer);
                    if (sep.type == TOKEN_COMMA) { lexer_next(lexer); continue; }
                    break;
                }
            }
            if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col,
                    "Expected ')' in chained call");
                return chained;
            }
            lexer_next(lexer); /* consume ) */
            int argc = 0; for (ASTNode *a = args; a; a = a->next) argc++;
            char *next_expr = (char*)malloc(256); if(next_expr) next_expr[0]=0; int next_expr_cap = 256; int p = 0;
            static int _chain_id = 0; int cid = _chain_id++;
            STMT_APPEND(next_expr, next_expr_cap, p,
                "({ char *__ct%d=_ltng_ds_fmt(\"%%s\",%s); const char *__ctr%d=_ltng_v_cstr(__ltng_call_indirect(__ct%d,_ltng_v_null(),%d,%d,%d",
                cid, *cexpr, cid, cid, cline > 0 ? cline : 1, ccol > 0 ? ccol : 1, argc);
            /* p grown dynamically */
            for (ASTNode *a = args; a ; a = a->next) {
                if (a->var_type == TYPE_STRING && a->value[0] == '"' && strstr(a->value, "{(") != NULL) {
                    STMT_APPEND(next_expr, next_expr_cap, p, ", ");
                    append_arg_expr(&next_expr, &p, &next_expr_cap, a, 0, table);
                }
                else if (a->var_type == TYPE_STRING && a->value[0] == '"')
                    STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
                else if (a->is_variable && a->value[0] != '\0')
                    STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
                else if ((a->var_type == TYPE_STRING || a->var_type == TYPE_OBJECT || a->var_type == TYPE_CHAR) && a->value[0] != '\0')
                    STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
                else if (a->var_type == TYPE_BOOL && a->value[0] != '\0')
                    STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(((%s)?\"true\":\"false\"))", a->value);
                else if (a->value[0] == '\0')
                    STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(\"\")");
                else if (a->var_type == TYPE_INT)
                    STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_int((long long)(%s))", a->value);
                else if (a->var_type == TYPE_FLOAT)
                    STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_float((double)(%s))", a->value);
                else
                    STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_num((double)(%s))", a->value);
                /* p grown dynamically */
            }
            STMT_APPEND(next_expr, next_expr_cap, p, ")); free(__ct%d); __ctr%d; })", cid, cid);
            if (p < next_expr_cap) next_expr[p] = 0;
            SNPRINTF_FULL(*cexpr, *cexpr_cap, "%s", next_expr);
            continue;
        } else if (lexer_peek(lexer).type == TOKEN_DOT) {
            int saved_dot = lexer->current;
            lexer_next(lexer); /* consume . */
            Token mname = lexer_peek(lexer);
            /* Array method chain on expression result (e.g. getArray().sort()) */
            if (((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                 ((strcmp(mname.value,"push")==0||strcmp(mname.value,"pop")==0||strcmp(mname.value,"insert")==0||
                   strcmp(mname.value,"remove")==0||strcmp(mname.value,"contains")==0||strcmp(mname.value,"indexof")==0||
                   strcmp(mname.value,"sort")==0||strcmp(mname.value,"reverse")==0||strcmp(mname.value,"copy")==0||strcmp(mname.value,"slice")==0) &&
                  (lexer->current + 1 < lexer->count && lexer->tokens[lexer->current + 1].type == TOKEN_LPAREN))) ||
                ((strcmp(mname.value,"length")==0) && (lexer->current + 1 >= lexer->count || lexer->tokens[lexer->current + 1].type != TOKEN_LPAREN))) {
                lexer_next(lexer); /* consume method name */
                static int _ahc_id = 0; int aid = _ahc_id++;
                char *prefix = (char*)malloc(16384); int prefix_cap = 16384; if(!prefix){SNPRINTF_FULL(*cexpr, *cexpr_cap, "%s", "");chained=1;continue;} prefix[0]=0; int pp = 0;
                STMT_APPEND(prefix,prefix_cap,pp,
                    "char *__ahsrc%d=_ltng_ds_new(%s); _ltng_ah *__ah%d=_ltng_ah_unpack(__ahsrc%d); LtngValue *__td%d=NULL; int __tl%d=0,__tc%d=0; if(__ah%d){ _ltng_arr_copy(__ah%d->d,&__td%d,&__tl%d,&__tc%d,__ah%d->len); } ",
                    aid,*cexpr,aid,aid,aid,aid,aid,aid,aid,aid,aid,aid,aid);
                char *final_expr = (char*)malloc(4096); if(!final_expr){SNPRINTF_FULL(*cexpr, *cexpr_cap, "%s", "\"\"");chained=1;continue;} strcpy(final_expr,"\"\""); int chain_err=0; int has_scalar=0; int step=0; int result_is_array=0;
                Token cm = mname; int has_chain=1;
                while (has_chain && !chain_err) {
                    step++; result_is_array=0;
                    if (strcmp(cm.value,"length")==0) {
                        SNPRINTF_FULL(final_expr, (int){0},"({ _ltng_retbuf_fmt(\"%%d\", (int)(__tl%d)); })", aid);
                        has_scalar = 1;
                        has_chain = 0;
                        break;
                    }
                    if (lexer_peek(lexer).type != TOKEN_LPAREN) { chain_err=1; break; }
                    lexer_next(lexer);
                    has_scalar = 1; (void)has_scalar;
                    if (strcmp(cm.value,"copy")==0) {
                        if(lexer_peek(lexer).type!=TOKEN_RPAREN){chain_err=1;break;} lexer_next(lexer);
                        /* copy is no-op on temp (already a copy), but keep as temp */
                        if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                            lexer_next(lexer);
                            char *_ix=(char*)malloc(256); int _ix_cap256 = 256; if(_ix)_ix[0]=0;
                            collect_expression(lexer,table,&_ix,&_ix_cap256,1,0,NULL,NULL,NULL,NULL);
                            if(lexer_peek(lexer).type==TOKEN_RBRACKET) lexer_next(lexer);
                            SNPRINTF_FULL(final_expr, (int){0},"({ int __i=(int)(%s); if(__i>0)__i--; else if(__i<0)__i=__tl%d+__i; (__i>=0&&__i<__tl%d)?_ltng_ds_new(_ltng_v_cstr(__td%d[__i])):_ltng_ds_new(\"\"); })",_ix,aid,aid,aid);
                            free(_ix); has_scalar=1;
                        } else {
                            SNPRINTF_FULL(final_expr, (int){0},"_ltng_ah_pack(__td%d,__tl%d,__tc%d)",aid,aid,aid);
                            result_is_array = 1; has_scalar = 0;
                        }
                    } else if (strcmp(cm.value,"slice")==0) {
                        char *s0=(char*)malloc(256); int s0_cap256 = 256; char *s1=(char*)malloc(256); int s1_cap256 = 256; if(s0)s0[0]=0; if(s1)s1[0]=0;
                        collect_expression(lexer,table,&s0, &s0_cap256,1,1,NULL,NULL,NULL,NULL);
                        if(lexer_peek(lexer).type!=TOKEN_COMMA){chain_err=1;break;} lexer_next(lexer);
                        collect_expression(lexer,table,&s1, &s1_cap256,1,0,NULL,NULL,NULL,NULL);
                        if(lexer_peek(lexer).type!=TOKEN_RPAREN){chain_err=1;break;} lexer_next(lexer);
                        STMT_APPEND(prefix,prefix_cap,pp,"{ LtngValue *__ns=NULL; int __nl=0,__nc=0; _ltng_arr_slice(__td%d,__tl%d,(int)(%s),(int)(%s),&__ns,&__nl,&__nc); for(int _i=0;_i<__tl%d;_i++){_ltng_arr_release_v(__td%d[_i]); if(0)(void)__td%d[_i].tag;} free(__td%d); __td%d=__ns; __tl%d=__nl; __tc%d=__nc; } ",aid,aid,s0,s1,aid,aid,aid,aid,aid,aid,aid);
                        if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                            lexer_next(lexer);
                            char *_ix=(char*)malloc(256); int _ix_cap256 = 256; if(_ix)_ix[0]=0;
                            collect_expression(lexer,table,&_ix,&_ix_cap256,1,0,NULL,NULL,NULL,NULL);
                            if(lexer_peek(lexer).type==TOKEN_RBRACKET) lexer_next(lexer);
                            SNPRINTF_FULL(final_expr, (int){0},"({ int __i=(int)(%s); if(__i>0)__i--; else if(__i<0)__i=__tl%d+__i; (__i>=0&&__i<__tl%d)?_ltng_ds_new(_ltng_v_cstr(__td%d[__i])):_ltng_ds_new(\"\"); })",_ix,aid,aid,aid);
                            free(_ix); has_scalar=1;
                        } else {
                            SNPRINTF_FULL(final_expr, (int){0},"_ltng_ah_pack(__td%d,__tl%d,__tc%d)",aid,aid,aid);
                            result_is_array = 1; has_scalar = 0;
                        }
                    } else if (strcmp(cm.value,"push")==0) {
                        char *ae = (char*)malloc(256); int ae_cap256 = 256; if(ae) ae[0]=0; VarType at=collect_expression(lexer,table,&ae, &ae_cap256,1,0,NULL,NULL,NULL,NULL);
                        if(lexer_peek(lexer).type!=TOKEN_RPAREN){chain_err=1;break;} lexer_next(lexer);
                        const char *fmt=(at==TYPE_INT)?"%lld":(at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s";
                        const char *cast=(at==TYPE_INT)?"(long long)":(at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"";
                        STMT_APPEND(prefix,prefix_cap,pp,"char *__v%d_%d = _ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_push(&__td%d,&__tl%d,&__tc%d,__v%d_%d); free(__v%d_%d); ",aid,step,fmt,cast,ae,aid,aid,aid,aid,step,aid,step);
                        SNPRINTF_FULL(final_expr, (int){0},"({ _ltng_retbuf_fmt(\"%%s\",_ltng_v_cstr(__td%d[__tl%d-1])); })",aid,aid);
                    } else if (strcmp(cm.value,"pop")==0) {
                        if(lexer_peek(lexer).type==TOKEN_RPAREN){ lexer_next(lexer); STMT_APPEND(prefix,prefix_cap,pp,"char *__pv%d_%d=_ltng_arr_pop(__td%d,&__tl%d); ",aid,step,aid,aid); SNPRINTF_FULL(final_expr, (int){0},"__pv%d_%d",aid,step); }
                        else { char *ie = (char*)malloc(256); int ie_cap256 = 256; if(ie) ie[0]=0; collect_expression(lexer,table,&ie, &ie_cap256,1,0,NULL,NULL,NULL,NULL); if(lexer_peek(lexer).type!=TOKEN_RPAREN){chain_err=1;break;} lexer_next(lexer); STMT_APPEND(prefix,prefix_cap,pp,"char *__pv%d_%d=_ltng_arr_pop_index(__td%d,&__tl%d,(int)(%s)); ",aid,step,aid,aid,ie); SNPRINTF_FULL(final_expr, (int){0},"__pv%d_%d",aid,step); }
                    } else if (strcmp(cm.value,"insert")==0) {
                        char *ie = (char*)malloc(256); int ie_cap256 = 256; if(ie) ie[0]=0; collect_expression(lexer,table,&ie, &ie_cap256,1,1,NULL,NULL,NULL,NULL);
                        if(lexer_peek(lexer).type!=TOKEN_COMMA){chain_err=1;break;} lexer_next(lexer);
                        char *ae = (char*)malloc(256); int ae_cap256 = 256; if(ae) ae[0]=0; VarType at=collect_expression(lexer,table,&ae, &ae_cap256,1,0,NULL,NULL,NULL,NULL);
                        if(lexer_peek(lexer).type!=TOKEN_RPAREN){chain_err=1;break;} lexer_next(lexer);
                        const char *fmt=(at==TYPE_INT)?"%lld":(at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s";
                        const char *cast=(at==TYPE_INT)?"(long long)":(at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"";
                        STMT_APPEND(prefix,prefix_cap,pp,"char *__iv%d_%d = _ltng_ds_fmt(\"%s\",%s(%s)); _ltng_arr_insert(&__td%d,&__tl%d,&__tc%d,(int)(%s),__iv%d_%d); free(__iv%d_%d); ",aid,step,fmt,cast,ae,aid,aid,aid,ie,aid,step,aid,step);
                        SNPRINTF_FULL(final_expr, (int){0},"({ int __ii=(int)(%s); if(__ii<0)__ii=__tl%d+__ii; if(__ii<0)__ii=0; if(__ii>__tl%d)__ii=__tl%d; _ltng_retbuf_fmt(\"%%s\",_ltng_v_cstr(__td%d[__ii])); })",ie,aid,aid,aid,aid);
                    } else if (strcmp(cm.value,"remove")==0) {
                        char *ie = (char*)malloc(256); int ie_cap256 = 256; if(ie) ie[0]=0; collect_expression(lexer,table,&ie, &ie_cap256,1,0,NULL,NULL,NULL,NULL);
                        if(lexer_peek(lexer).type!=TOKEN_RPAREN){chain_err=1;break;} lexer_next(lexer);
                        STMT_APPEND(prefix,prefix_cap,pp,"char *__rv%d_%d=_ltng_arr_pop_index(__td%d,&__tl%d,(int)(%s)); ",aid,step,aid,aid,ie);
                        SNPRINTF_FULL(final_expr, (int){0},"__rv%d_%d",aid,step);
                    } else if (strcmp(cm.value,"sort")==0) {
                        if(lexer_peek(lexer).type!=TOKEN_RPAREN){chain_err=1;break;} lexer_next(lexer);
                        STMT_APPEND(prefix,prefix_cap,pp,"_ltng_arr_sort(__td%d,__tl%d); ",aid,aid);
                        SNPRINTF_FULL(final_expr, (int){0},"({ _ltng_retbuf_fmt(\"true\"); })");
                    } else if (strcmp(cm.value,"reverse")==0) {
                        if(lexer_peek(lexer).type!=TOKEN_RPAREN){chain_err=1;break;} lexer_next(lexer);
                        STMT_APPEND(prefix,prefix_cap,pp,"_ltng_arr_reverse(__td%d,__tl%d); ",aid,aid);
                        SNPRINTF_FULL(final_expr, (int){0},"({ _ltng_retbuf_fmt(\"true\"); })");
                    } else if (strcmp(cm.value,"contains")==0) {
                        char *ae = (char*)malloc(256); int ae_cap256 = 256; if(ae) ae[0]=0; VarType at=collect_expression(lexer,table,&ae, &ae_cap256,1,0,NULL,NULL,NULL,NULL);
                        if(lexer_peek(lexer).type!=TOKEN_RPAREN){chain_err=1;break;} lexer_next(lexer);
                        const char *fmt=(at==TYPE_INT)?"%lld":(at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s";
                        const char *cast=(at==TYPE_INT)?"(long long)":(at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"";
                        STMT_APPEND(prefix,prefix_cap,pp,"char *__cv%d_%d = _ltng_ds_fmt(\"%s\",%s(%s)); int __cr%d_%d=_ltng_arr_contains(__td%d,__tl%d,__cv%d_%d); free(__cv%d_%d); ",aid,step,fmt,cast,ae,aid,step,aid,aid,aid,step,aid,step);
                        SNPRINTF_FULL(final_expr, (int){0},"({ _ltng_retbuf_fmt(\"%%s\",__cr%d_%d?\"true\":\"false\"); })",aid,step);
                    } else if (strcmp(cm.value,"indexof")==0) {
                        char *ae = (char*)malloc(256); int ae_cap256 = 256; if(ae) ae[0]=0; VarType at=collect_expression(lexer,table,&ae, &ae_cap256,1,0,NULL,NULL,NULL,NULL);
                        if(lexer_peek(lexer).type!=TOKEN_RPAREN){chain_err=1;break;} lexer_next(lexer);
                        const char *fmt=(at==TYPE_INT)?"%lld":(at==TYPE_FLOAT||at==TYPE_NUM)?"%g":"%s";
                        const char *cast=(at==TYPE_INT)?"(long long)":(at==TYPE_FLOAT||at==TYPE_NUM)?"(double)":"";
                        STMT_APPEND(prefix,prefix_cap,pp,"char *__ix%d_%d = _ltng_ds_fmt(\"%s\",%s(%s)); int __ir%d_%d=_ltng_arr_indexof(__td%d,__tl%d,__ix%d_%d); free(__ix%d_%d); ",aid,step,fmt,cast,ae,aid,step,aid,aid,aid,step,aid,step);
                        SNPRINTF_FULL(final_expr, (int){0},"({ _ltng_retbuf_fmt(\"%%d\",__ir%d_%d); })",aid,step);
                    } else { chain_err=1; break; }
                    has_chain=0;
                    if(lexer_peek(lexer).type==TOKEN_DOT){ int sd=lexer->current; lexer_next(lexer); Token nm=lexer_peek(lexer); if((nm.type==TOKEN_IDENT||token_is_name(nm)) && (strcmp(nm.value,"push")==0||strcmp(nm.value,"pop")==0||strcmp(nm.value,"insert")==0||strcmp(nm.value,"remove")==0||strcmp(nm.value,"contains")==0||strcmp(nm.value,"indexof")==0||strcmp(nm.value,"sort")==0||strcmp(nm.value,"reverse")==0||strcmp(nm.value,"copy")==0||strcmp(nm.value,"slice")==0||strcmp(nm.value,"length")==0)){ lexer_next(lexer); cm=nm; has_chain=1; } else lexer->current=sd; }
                }
                if (chain_err) { SNPRINTF_FULL(*cexpr, *cexpr_cap, "%s", "\"\""); free(prefix); free(final_expr); }
                else {
                    int _fres_ap = (strstr(final_expr, "_ltng_ah_pack(") == NULL && strstr(final_expr, "_ltng_arena_push(") == NULL);
                    char *buf = _ltng_cfmt(_fres_ap
                        ? "({ %schar *__fres%d=(char*)(%s); for(int _i=0;_i<__tl%d;_i++){_ltng_arr_release_v(__td%d[_i]); if(0)(void)__td%d[_i].tag;} free(__td%d); _ltng_ah_free(__ah%d); free(__ahsrc%d); _ltng_arena_push_once(__fres%d); })"
                        : "({ %schar *__fres%d=(char*)(%s); for(int _i=0;_i<__tl%d;_i++){_ltng_arr_release_v(__td%d[_i]); if(0)(void)__td%d[_i].tag;} free(__td%d); _ltng_ah_free(__ah%d); free(__ahsrc%d); __fres%d; })",
                        prefix,aid,final_expr,aid,aid,aid,aid,aid,aid,aid);
                    if(buf){ SNPRINTF_FULL(*cexpr, *cexpr_cap, "%s", buf); free(buf); }
                    else SNPRINTF_FULL(*cexpr, *cexpr_cap, "%s", "");
                    free(prefix); free(final_expr);
                    if (out_type) *out_type = result_is_array ? TYPE_ARRAY : TYPE_STRING;
                }
                chained = 1;
                continue;
            }
            /* UFCS method chain on expression result: expr.method(args)
               Value-consumed context: keep receiver intact, use return value. */
            if (!((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                  is_function_name_scoped(table, mname.value) &&
                  lexer->current + 1 < lexer->count &&
                  lexer->tokens[lexer->current + 1].type == TOKEN_LPAREN)) {
                lexer->current = saved_dot;
                break;
            }
            lexer_next(lexer); /* consume method name */
            lexer_next(lexer); /* consume ( */
            /* Build receiver arg from current cexpr string */
            ASTNode *recv = create_node(NODE_PARAM, "", "");
            recv->is_expr = 1;
            recv->var_type = TYPE_STRING;
            { free(recv->value); recv->value = ltng_strdup(*cexpr); }
            ASTNode *call = parse_call_node(lexer, table, mname.value, mname.line, mname.col, recv);
            if (call->is_base_assign) {
                /* Value-consumed context: keep receiver intact, use return value */
                call->is_base_assign = 0;
            }
            build_call_cexpr(call, cexpr, cexpr_cap, table);
            chained = 1;
            continue;
        }
        break;
    }
    return chained;
}

ASTNode *make_receiver_arg(SymbolTable *table, Token rtok) {
    ASTNode *recv = create_node(NODE_PARAM, "", "");
    char *rm = mangle_name_alloc(rtok.value);
    if (symbol_table_has(table, rm)) {
        recv->is_variable = 1;
        { free(recv->value); recv->value = ltng_strdup(rm); }
        recv->var_type = symbol_table_get(table, rm);
    } else if (symbol_table_has(table, rtok.value)) {
        recv->is_variable = 1;
        { free(recv->value); recv->value = ltng_strdup(rtok.value); }
        recv->var_type = symbol_table_get(table, rtok.value);
    } else {
        recv->is_expr = 1;
        { free(recv->value); recv->value = ltng_strdup(rtok.value); }
        recv->var_type = TYPE_NULL;
    }
    return recv;
}

int get_function_passthrough_param(const char *fname);

/* Match a bare C identifier (allowing surrounding spaces) into out.
   Returns 1 on success. */
static int dynamic_add_bare_ident(const char *s, size_t len, char *out, size_t outsz) {
    while (len > 0 && (*s == ' ' || *s == '\t')) { s++; len--; }
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) len--;
    if (len == 0 || len >= outsz) return 0;
    if (!(isalpha((unsigned char)s[0]) || s[0] == '_')) return 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (!(isalnum((unsigned char)c) || c == '_')) return 0;
    }
    memcpy(out, s, len);
    out[len] = '\0';
    return 1;
}

/* Map an identifier used in a return expression to a parameter index. */
static int dynamic_add_param_index(ASTNode *fn, const char *ident) {
    int i = 0;
    for (ASTNode *p = fn->params; p; p = p->next, i++) {
        if ((p->for_var[0] && strcmp(p->for_var, ident) == 0) ||
            (p->name[0] && strcmp(p->name, ident) == 0))
            return i;
    }
    return -1;
}

/* Collect param indices referenced by a dynamic-add _ltng_add_sn tree.
   Accepts bare param identifiers and nested _ltng_add_sn(...) nodes.
   Returns 1 if the whole expression is composed only of such nodes and
   references at least 2 param slots (possibly same? no - require >=1 and all are params). */
static int collect_dynamic_add_param_mask(ASTNode *fn, const char *expr, unsigned int *mask, int *count) {
    if (!expr) return 0;
    while (*expr == ' ' || *expr == '\t') expr++;
    /* strip outer parens that wrap whole expr */
    {
        size_t len = strlen(expr);
        while (len > 0 && (expr[len - 1] == ' ' || expr[len - 1] == '\t')) len--;
        if (len >= 2 && expr[0] == '(') {
            int depth = 0, wraps = 1;
            for (size_t i = 0; i < len; i++) {
                if (expr[i] == '(') depth++;
                else if (expr[i] == ')') { depth--; if (depth == 0 && i + 1 < len) { wraps = 0; break; } }
            }
            if (wraps && depth == 0) {
                size_t il = len - 2;
                char *tmp = (char*)malloc(il + 1); if (!tmp) return 0;
                memcpy(tmp, expr + 1, il); tmp[il] = '\0';
                int _r = collect_dynamic_add_param_mask(fn, tmp, mask, count);
                free(tmp);
                return _r;
            }
        }
    }
    const char *pfx = "_ltng_add_sn(";
    size_t pl = strlen(pfx);
    if (strncmp(expr, pfx, pl) == 0) {
        /* find matching close paren */
        size_t len = strlen(expr);
        if (len < pl + 2 || expr[len - 1] != ')') return 0;
        /* split args at top-level comma */
        const char *inner = expr + pl;
        size_t il = len - pl - 1;
        int depth = 0, found = 0; size_t comma = 0;
        for (size_t k = 0; k < il; k++) {
            char c = inner[k];
            if (c == '(') depth++;
            else if (c == ')') depth--;
            else if (c == ',' && depth == 0) { comma = k; found = 1; break; }
        }
        if (!found) return 0;
        char *left = (char*)malloc(comma + 1);
        char *right = (char*)malloc(il - comma);
        if (!left || !right) { free(left); free(right); return 0; }
        memcpy(left, inner, comma); left[comma] = '\0';
        memcpy(right, inner + comma + 1, il - comma - 1); right[il - comma - 1] = '\0';
        {
            int _r = collect_dynamic_add_param_mask(fn, left, mask, count)
                && collect_dynamic_add_param_mask(fn, right, mask, count);
            free(left); free(right);
            return _r;
        }
    }
    /* bare identifier = param? */
    size_t _idlen = strlen(expr);
    char *id = (char*)malloc(_idlen + 1);
    if (!id) return 0;
    if (!dynamic_add_bare_ident(expr, _idlen, id, _idlen + 1)) { free(id); return 0; }
    int idx = dynamic_add_param_index(fn, id);
    if (idx < 0 || idx >= 32) { free(id); return 0; }
    *mask |= (1u << idx);
    (*count)++;
    free(id);
    return 1;
}

/* Detect the dynamic-add function shape:
       function f(a, b) { return a + b }  (and paren/nested/_ltng_add_sn-chain variants)
   i.e. an unannotated function whose entire body is one return of an expression
   composed only of _ltng_add_sn() over bare parameters. On success returns 1 and
   sets *out_mask to the bitmask of referenced parameter indices. */
static int detect_dynamic_add_params(ASTNode *fn, unsigned int *out_mask) {
    if (!fn || fn->has_return_type || !fn->body) return 0;
    ASTNode *st = fn->body;
    if (st->next) return 0; /* exactly one statement */
    if (st->type != NODE_RETURN || !st->value || !st->value[0]) return 0;
    const char *expr = st->value;
    /* quick reject: must involve _ltng_add_sn */
    if (!strstr(expr, "_ltng_add_sn(")) return 0;
    unsigned int mask = 0; int count = 0;
    if (!collect_dynamic_add_param_mask(fn, expr, &mask, &count)) return 0;
    if (count < 2 || mask == 0) return 0;
    *out_mask = mask;
    return 1;
}

static VarType call_arg_type_at(ASTNode *args, int idx) {
    int i = 0;
    for (ASTNode *a = args; a; a = a->next, i++)
        if (i == idx) return a->var_type;
    return TYPE_NULL;
}

static VarType call_arg_elem_type_at(ASTNode *args, int idx) {
    int i = 0;
    for (ASTNode *a = args; a; a = a->next, i++)
        if (i == idx) return a->array_elem_type;
    return TYPE_NULL;
}

/* Detect array-index expression shape over a single array param:
       function f(a) { return a[1] + a[2] }  (add of same-param arr_gets)
       function f(a) { return a[1] }          (single arr_get)
   Also matches _ltng_add_sn trees that contain arr_gets of the same param.
   On success, writes the parameter index to out_p and returns 1.
   The caller specializes the numeric/string result from the actual argument's
   array element type. */
static int detect_array_index_add_param(ASTNode *fn, int *out_p) {
    if (!fn || fn->has_return_type || !fn->body) return 0;
    ASTNode *st = fn->body;
    if (st->next) return 0;
    if (st->type != NODE_RETURN || !st->value || !st->value[0]) return 0;
    const char *expr = st->value;
    const char *pat = "_ltng_arr_get(";
    const char *suf = "__ah->d";
    const char *p = expr;
    int seen = 0;
    char *pname = NULL;
    while ((p = strstr(p, pat)) != NULL) {
        p += strlen(pat);
        while (*p == ' ' || *p == '\t') p++;
        const char *q = strstr(p, suf);
        if (!q) { free(pname); return 0; }
        size_t nl = (size_t)(q - p);
        if (nl == 0) { free(pname); return 0; }
        char *cur = (char*)malloc(nl + 1);
        if (!cur) { free(pname); return 0; }
        memcpy(cur, p, nl);
        cur[nl] = '\0';
        if (seen == 0) { pname = cur; }
        else if (strcmp(pname, cur) != 0) { free(cur); free(pname); return 0; }
        else { free(cur); }
        seen++;
        p = q + strlen(suf);
    }
    if (seen < 1) { free(pname); return 0; }
    /* Must be either a single arr_get expression or an _ltng_add_sn chain containing them.
       Reject if it references other params as bare idents in a way that suggests mixed use. */
    /* Accept: contains _ltng_add_sn or is just an arr_get block */
    if (seen == 1 && strstr(expr, "_ltng_add_sn(") == NULL) {
        /* single element access - ok */
    } else {
        /* multi-element or add form: require _ltng_add_sn presence */
        if (strstr(expr, "_ltng_add_sn(") == NULL) { free(pname); return 0; }
    }
    int idx = dynamic_add_param_index(fn, pname);
    free(pname);
    if (idx < 0) return 0;
    *out_p = idx;
    return 1;
}

static int is_numeric_vartype(VarType t) {
    return t == TYPE_INT || t == TYPE_FLOAT || t == TYPE_NUM;
}

static VarType g_last_passthrough_array_elem_type = TYPE_NULL;
static int g_last_passthrough_array_allowed = 0;

/* Get the effective result type of a call, applying pass-through specialization
   when feasible. For direct calls to pass-through functions, uses the argument
   type of the passed-through parameter. */
VarType infer_call_result_type(ASTNode *call) {
    g_last_passthrough_array_elem_type = TYPE_NULL;
    g_last_passthrough_array_allowed = 0;
    if (!call) return TYPE_STRING;
    if (strcmp(call->name, "__ltng_indirect") == 0) return TYPE_NULL; /* dynamic/unknown: preserve legacy numeric behavior */

    /* Dynamic add of two parameters: the result is numeric when both actual
       arguments are numeric, otherwise it is string concatenation. This resolves
       typeof(add(1, 2)) => num while keeping typeof(add("a", "b")) => string. */
    {
        ASTNode *dfn = find_function_node_by_cname(call->name);
        if (!dfn) dfn = find_function_ast_by_name(call->name);
        unsigned int da_mask = 0;
        if (detect_dynamic_add_params(dfn, &da_mask)) {
            int all_num = 1, any = 0;
            for (int pi = 0; pi < 32; pi++) {
                if (!(da_mask & (1u << pi))) continue;
                any = 1;
                VarType ta = call_arg_type_at(call->args, pi);
                if (!is_numeric_vartype(ta)) { all_num = 0; break; }
            }
            if (any && all_num) return TYPE_NUM;
            return TYPE_STRING;
        }
        /* Array-index add of one parameter: numeric when the actual argument's
           element type is numeric, otherwise string. */
        int aidx = -1;
        if (detect_array_index_add_param(dfn, &aidx)) {
            /* mark param as array in funcinfo for call-site ABI propagation */
            FuncInfo *_afi = find_funcinfo_by_cname(call->name);
            if (!_afi) { for (int _i=0; _i<g_func_count; _i++) { if (strcmp(g_funcs[_i].src, call->name)==0) { _afi=&g_funcs[_i]; break; } } }
            if (_afi && aidx >= 0 && aidx < 32) _afi->array_param_mask |= (1u << aidx);
            /* also mark AST param node */
            { int _pi=0; for (ASTNode *_pp=dfn->params; _pp; _pp=_pp->next,_pi++){ if(_pi==aidx){ _pp->var_type = TYPE_ARRAY; break; } } }
            VarType et = call_arg_elem_type_at(call->args, aidx);
            if (is_numeric_vartype(et)) return TYPE_NUM;
            if (et == TYPE_NULL) return TYPE_NULL; /* unknown/mixed elem - preserve dynamic dtype */
            return TYPE_STRING;
        }
    }

    /* Check for pass-through specialization */
    int pt = get_function_passthrough_param(call->name);
    if (pt >= 0) {
        /* Guard: array-index-add/expr returns are not real passthroughs. */
        ASTNode *_dfn_pt = find_function_node_by_cname(call->name);
        if (!_dfn_pt) _dfn_pt = find_function_ast_by_name(call->name);
        int _aidx_pt = -1;
        if (detect_array_index_add_param(_dfn_pt, &_aidx_pt)) pt = -1;
    }
    if (pt >= 0) {
        /* Find the argument for parameter pt in the expanded args list */
        int idx = 0;
        for (ASTNode *a = call->args; a; a = a->next, idx++) {
            if (idx == pt) {
                VarType at = a->var_type;
                /* Treat unknown/void/null as non-specializable string pass-through */
                if (at == TYPE_INT || at == TYPE_FLOAT || at == TYPE_NUM || at == TYPE_BOOL || at == TYPE_STRING || at == TYPE_CHAR || at == TYPE_ARRAY || at == TYPE_OBJECT) {
                    if (at == TYPE_ARRAY) {
                        g_last_passthrough_array_elem_type = call_arg_elem_type_at(call->args, pt);
                        g_last_passthrough_array_allowed = 0;
                    }
                    return at;
                }
                /* Unknown arg type: keep dynamic to avoid forcing string. */
                return TYPE_NULL;
            }
        }
        /* pt might be in variadic rest args? unlikely for simple passthrough */
        return TYPE_NULL;
    }
    {
        VarType frt = infer_function_return_type(call->name);
        if (frt == TYPE_ARRAY) {
            FuncInfo *fi2 = find_funcinfo_by_cname(call->name);
            if (!fi2) { for (int i = 0; i < g_func_count; i++) { if (strcmp(g_funcs[i].src, call->name) == 0) { fi2 = &g_funcs[i]; break; } } }
            if (fi2 && fi2->return_array_source_param >= 0) {
                VarType _et = call_arg_elem_type_at(call->args, fi2->return_array_source_param);
                if (_et != TYPE_NULL) g_last_passthrough_array_elem_type = _et;
            }
        }
        return frt;
    }
}

/* Look up the inferred array element type of a function's return value so
   callers assigning an array returned from a call can keep element typing.
   Returns 1 when a known element type exists. */
int infer_function_array_elem_type(const char *cname, VarType *out_et, int *out_allowed) {
    if (!cname || !cname[0]) return 0;
    FuncInfo *fi = find_funcinfo_by_cname(cname);
    if (!fi) {
        for (int i = 0; i < g_func_count; i++) {
            if (strcmp(g_funcs[i].src, cname) == 0 || strcmp(g_funcs[i].name, cname) == 0) {
                fi = &g_funcs[i];
                break;
            }
        }
    }
    if (!fi) return 0;
    if (fi->return_array_elem_type == TYPE_NULL && fi->return_array_allowed_types == 0) return 0;
    if (out_et) *out_et = fi->return_array_elem_type;
    if (out_allowed) *out_allowed = fi->return_array_allowed_types;
    return 1;
}

int try_parse_sole_call_expr(Lexer *lexer, SymbolTable *table, char **cexpr, int *cexpr_cap, int allow_base_assign, VarType *out_type, char **out_call_cname) {
    (void)cexpr_cap; (void)allow_base_assign;
    Token first = lexer_peek(lexer);
    int saved = lexer->current;
    if (out_type) *out_type = TYPE_STRING;
    if (out_call_cname) *out_call_cname = NULL;
    ASTNode *call = NULL;
    int is_method_form = 0;

    if (first.type == TOKEN_IDENT && !is_callable_ident(table, first.value)) {
        /* method form? receiver.method( */
        lexer_next(lexer);
        if (lexer_peek(lexer).type == TOKEN_DOT) {
            lexer_next(lexer);
            Token mname = lexer_next(lexer);
            if ((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                lexer_peek(lexer).type == TOKEN_LPAREN &&
                is_function_name_scoped(table, mname.value)) {
                lexer_next(lexer);
                ASTNode *recv = make_receiver_arg(table, first);
                call = parse_call_node(lexer, table, mname.value, mname.line, mname.col, recv);
                is_method_form = 1;
            }
        }
        (void)is_method_form;
    if (!call) { lexer->current = saved; return 0; }
    } else if (first.type == TOKEN_IDENT && is_callable_ident(table, first.value)) {
        Token fname = lexer_next(lexer);
        if (lexer_peek(lexer).type != TOKEN_LPAREN) { lexer->current = saved; return 0; }
        lexer_next(lexer); /* consume ( */
        call = parse_call_node(lexer, table, fname.value, fname.line, fname.col, NULL);
    } else {
        lexer->current = saved;
        return 0;
    }

    if (call->is_base_assign) {
        /* Value-consumed sole-call context: keep receiver intact, use return value */
        call->is_base_assign = 0;
    }

    /* handle chained immediate calls: expr()(args)... */
    char *cur_expr = (char*)malloc(256); if(cur_expr) cur_expr[0]=0; int cur_expr_cap = 256;
    build_call_cexpr(call, &cur_expr, &cur_expr_cap, table);
    int chain = 0;
    while (lexer_peek(lexer).type == TOKEN_LPAREN) {
        chain = 1;
        int cline = lexer_peek(lexer).line;
        int ccol = lexer_peek(lexer).col;
        lexer_next(lexer); /* consume ( */
        /* parse args as indirect call */
        ASTNode *args = NULL, *last = NULL;
        if (lexer_peek(lexer).type != TOKEN_RPAREN) {
            while (1) {
                char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                VarType at = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                ASTNode *an = create_node(NODE_PARAM, "", arg_expr);
                an->var_type = at;
                an->is_expr = 1;
                an->v_sl = g_expr_sl; an->v_sc = g_expr_sc; an->v_el = g_expr_el; an->v_ec = g_expr_ec;
                if (!args) args = last = an; else { last->next = an; last = an; }
                Token sep = lexer_peek(lexer);
                if (sep.type == TOKEN_COMMA) { lexer_next(lexer); continue; }
                break;
            }
        }
        if (lexer_peek(lexer).type != TOKEN_RPAREN) { lexer->current = saved; return 0; }
        lexer_next(lexer); /* consume ) */
        int argc = 0; for (ASTNode *a = args; a; a = a->next) argc++;
        char *next_expr = (char*)malloc(256); if(next_expr) next_expr[0]=0; int next_expr_cap = 256;
        int p = 0;
        static int _scid = 0; int cid = _scid++;
        STMT_APPEND(next_expr, next_expr_cap, p, "({ char *__ct%d=_ltng_ds_fmt(\"%%s\",%s); const char *__ctr%d=_ltng_v_cstr(__ltng_call_indirect(__ct%d,_ltng_v_null(),%d,%d,%d",
            cid, cur_expr, cid, cid, cline>0?cline:1, ccol>0?ccol:1, argc);
        /* p grown dynamically */
        for (ASTNode *a = args; a ; a = a->next) {
            if (a->var_type == TYPE_STRING && a->value[0] == '"' && strstr(a->value, "{(") != NULL) {
                STMT_APPEND(next_expr, next_expr_cap, p, ", ");
                append_arg_expr(&next_expr, &p, &next_expr_cap, a, 0, table);
            }
            else if (a->var_type == TYPE_STRING && a->value[0] == '"')
                STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
            else if (a->is_variable && a->value[0] != '\0')
                STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
            else if ((a->var_type == TYPE_STRING || a->var_type == TYPE_OBJECT || a->var_type == TYPE_CHAR) && a->value[0] != '\0')
                STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
            else if (a->var_type == TYPE_BOOL && a->value[0] != '\0')
                STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(((%s)?\"true\":\"false\"))", a->value);
            else if (a->value[0] == '\0')
                STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(\"\")");
            else if (a->var_type == TYPE_INT)
                STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_int((long long)(%s))", a->value);
            else if (a->var_type == TYPE_FLOAT)
                STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_float((double)(%s))", a->value);
            else
                STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_num((double)(%s))", a->value);
            /* p grown dynamically */
        }
        STMT_APPEND(next_expr, next_expr_cap, p, ")); free(__ct%d); __ctr%d; })", cid, cid);
        if (p < next_expr_cap) next_expr[p] = 0;
        SNPRINTF_FULL(cur_expr, (int){0}, "%s", next_expr);
    }

    Token after = lexer_peek(lexer);
    if (after.type != TOKEN_NEWLINE && after.type != TOKEN_EOF && after.type != TOKEN_RBRACE) {
        lexer->current = saved; return 0;
    }
    SNPRINTF_FULL(*cexpr, *cexpr_cap, "%s", cur_expr);
    if (out_type) {
        if (chain) *out_type = TYPE_STRING; /* chained indirect/dynamic result */
        else if (strcmp(call->name, "__ltng_indirect") == 0) *out_type = TYPE_STRING;
        else *out_type = infer_call_result_type(call);
    }
    if (out_call_cname && !chain) {
        *out_call_cname = ltng_strdup(call->name);
    }
    return 1;
}


static int parse_object_literal_schema(Lexer *lexer, SymbolTable *table, const char *cname, ObjSchema *schema, int register_nested) {
    /* assumes '{' consumed. fills schema and registers nested object schemas. */
    memset(schema, 0, sizeof(*schema));
    schema->var = ltng_strdup(cname ? cname : "");
    schema->default_val = ltng_strdup("");

    /* skip leading newlines */
    while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);

    while (lexer_peek(lexer).type != TOKEN_RBRACE && lexer_peek(lexer).type != TOKEN_EOF) {
        while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
        if (lexer_peek(lexer).type == TOKEN_RBRACE) break;

        Token fname = lexer_next(lexer);
        /* JSON-style quoted keys, or unquoted identifier keys (variable naming standard) */
        if (fname.type != TOKEN_STRING && fname.type != TOKEN_IDENT && !token_is_name(fname)) {
            error_state_add(parser_errors, fname.line, fname.col,
                "Expected object key (quoted string or identifier) in object literal");
            if (fname.type == TOKEN_EOF) break;
            continue;
        }
        /* reject reserved words as bare keys (ambiguous / not variable-name identifiers) */
        if (fname.type != TOKEN_STRING && is_ltng_reserved(fname.value)) {
            error_state_add(parser_errors, fname.line, fname.col,
                "Cannot use reserved word as unquoted object key");
            continue;
        }

        int _dup_key = 0;
        for (int _dk = 0; _dk < schema->count; _dk++) {
            if (schema->fields[_dk].name && strcmp(schema->fields[_dk].name, fname.value) == 0) {
                error_state_add(parser_errors, fname.line, fname.col,
                    "Duplicate key in object literal");
                _dup_key = 1;
                break;
            }
        }

        Token sep = lexer_next(lexer);
        if (sep.type != TOKEN_COLON) {
            error_state_add(parser_errors, sep.line, sep.col,
                "Expected ':' after object key");
            skip_to_newline(lexer);
            while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
            continue;
        }
        if (_dup_key) {
            /* consume value token(s) conservatively so we can continue parsing */
            Token v = lexer_peek(lexer);
            if (v.type == TOKEN_LBRACE) {
                lexer_next(lexer);
                ObjSchema _tmp;
                parse_object_literal_schema(lexer, table, "__dup_obj__", &_tmp, 0);
                objschema_free(&_tmp);
            } else if (v.type == TOKEN_LBRACKET) {
                static int _dup_arr = 0; _dup_arr++;
                char *_tn = _ltng_cfmt("__dup_arr_%d", _dup_arr);
                char *_tm = mangle_name_alloc(_tn); free(_tn);
                ASTNode *an = create_node(NODE_ARRAY_LIT, _tm, "");
                lexer_next(lexer);
                parse_array_literal(lexer, table, an);
                free_node_list(an); free(_tm);
            } else {
                /* simple literal / ident / -number */
                if (v.type == TOKEN_MINUS && lexer->current + 1 < lexer->count &&
                    (lexer->tokens[lexer->current+1].type == TOKEN_INT_LIT || lexer->tokens[lexer->current+1].type == TOKEN_FLOAT_LIT)) {
                    lexer_next(lexer); lexer_next(lexer);
                } else if (v.type != TOKEN_RBRACE && v.type != TOKEN_COMMA && v.type != TOKEN_NEWLINE && v.type != TOKEN_EOF) {
                    lexer_next(lexer);
                }
            }
            while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
            if (lexer_peek(lexer).type == TOKEN_COMMA) {
                lexer_next(lexer);
                while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
            }
            continue;
        }

        Token val = lexer_peek(lexer);
        objschema_ensure(schema, schema->count + 1);
        ObjField *f = (schema->count < schema->cap) ? &schema->fields[schema->count] : NULL;
        if (f) {
            { free(f->name); f->name = ltng_strdup(fname.value); }
            f->array_elem_count = 0; f->array_dim_count = 0; f->array_elem_type = TYPE_NULL;
            free(f->array_dims); f->array_dims = NULL;
            if (val.type == TOKEN_STRING) {
                lexer_next(lexer);
                f->type = TYPE_STRING;
                if (strstr(val.value, "{(") != NULL) {
                    char *_iexpr = ltng_build_interp_expr(val.value, table);
                    if (_iexpr) {
                        size_t _il = strlen(_iexpr);
                        char *_v = (char*)malloc(_il + 2);
                        if (_v) { _v[0] = '\x01'; memcpy(_v + 1, _iexpr, _il + 1); free(f->value); f->value = _v; }
                        else { free(f->value); f->value = ltng_strdup(val.value); }
                        free(_iexpr);
                    } else {
                        free(f->value); f->value = ltng_strdup(val.value);
                    }
                } else {
                    { free(f->value); f->value = ltng_strdup(val.value); }
                }
            } else if (val.type == TOKEN_INT_LIT) {
                lexer_next(lexer);
                f->type = TYPE_INT;
                { free(f->value); f->value = ltng_strdup(val.value); }
            } else if (val.type == TOKEN_FLOAT_LIT) {
                lexer_next(lexer);
                f->type = TYPE_FLOAT;
                { free(f->value); f->value = ltng_strdup(val.value); }
            } else if ((val.type == TOKEN_IDENT || token_is_name(val)) && (strcmp(val.value, "true") == 0 || strcmp(val.value, "false") == 0)) {
                lexer_next(lexer);
                f->type = TYPE_BOOL;
                { free(f->value); f->value = ltng_strdup(val.value); }
            } else if ((val.type == TOKEN_IDENT || token_is_name(val)) && strcmp(val.value, "null") == 0) {
                lexer_next(lexer);
                f->type = TYPE_NULL;
                { free(f->value); f->value = ltng_strdup("null"); }
            } else if (val.type == TOKEN_MINUS && (lexer->current+1 < lexer->count) &&
                       (lexer->tokens[lexer->current+1].type == TOKEN_INT_LIT || lexer->tokens[lexer->current+1].type == TOKEN_FLOAT_LIT)) {
                lexer_next(lexer); /* - */
                Token num = lexer_next(lexer);
                f->type = (num.type == TOKEN_FLOAT_LIT) ? TYPE_FLOAT : TYPE_INT;
                { char *_s = _ltng_cfmt("-%s", num.value); free(f->value); f->value = _s ? _s : ltng_strdup(""); }
            } else if (val.type == TOKEN_LBRACKET) {
                static int _obj_arr_fld = 0; _obj_arr_fld++;
                char *_tn = _ltng_cfmt("__obj_af_%d", _obj_arr_fld);
                char *_tm = mangle_name_alloc(_tn); free(_tn);
                ASTNode *an = create_node(NODE_ARRAY_LIT, _tm, "");
                lexer_next(lexer); /* consume [ */
                if (!parse_array_literal(lexer, table, an)) {
                    error_state_add(parser_errors, val.line, val.col, "Invalid array literal in object field");
                    free_node_list(an); free(_tm);
                    skip_to_newline(lexer);
                    while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
                    continue;
                }
                f->type = TYPE_ARRAY;
                free(f->value); f->value = ltng_strdup(an->value ? an->value : "");
                f->array_elem_count = an->array_elem_count;
                f->array_dim_count = an->array_dim_count;
                f->array_elem_type = an->array_elem_type;
                if (an->array_dim_count > 0 && an->array_dims) {
                    f->array_dims = (int*)malloc(sizeof(int)*an->array_dim_count);
                    if (f->array_dims) memcpy(f->array_dims, an->array_dims, sizeof(int)*an->array_dim_count);
                }
                free_node_list(an); free(_tm);
            } else if (val.type == TOKEN_LBRACE) {
                /* nested JSON object */
                lexer_next(lexer); /* consume { */
                char *subname = obj_resolve_field_alloc(cname, fname.value);
                ObjSchema sub;
                if (!parse_object_literal_schema(lexer, table, subname, &sub, register_nested)) {
                    free(subname);
                    objschema_free(&sub);
                    skip_to_newline(lexer);
                    while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
                    continue;
                }
                if (register_nested) obj_register(subname, &sub);
                f->type = TYPE_OBJECT;
                free(f->value); f->value = ltng_strdup(subname);
                objschema_free(&sub);
                free(subname);
            } else {
                error_state_add(parser_errors, val.line, val.col,
                    "Expected a literal value for object field");
                skip_to_newline(lexer);
                while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
                continue;
            }
            schema->count++;
        }

        /* JSON member separator: comma required between members, no trailing comma */
        while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
        if (lexer_peek(lexer).type == TOKEN_COMMA) {
            Token comma = lexer_next(lexer);
            while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
            if (lexer_peek(lexer).type == TOKEN_RBRACE) {
                error_state_add(parser_errors, comma.line, comma.col,
                    "Trailing comma is not allowed in JSON object literal");
            }
        } else if (lexer_peek(lexer).type != TOKEN_RBRACE && lexer_peek(lexer).type != TOKEN_EOF) {
            error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col,
                "Expected ',' or '}' after object field");
        }
    }

    if (lexer_peek(lexer).type == TOKEN_RBRACE) lexer_next(lexer);
    obj_build_all(schema);
    return 1;
}

int parse_object_literal(Lexer *lexer, SymbolTable *table, const char *mangled, int is_const, int is_assignment) {
    /* assumes '{' consumed. is_assignment: 1 when used in set (not a new declaration). */
    const char *cname = symbol_table_get_cname(table, mangled);
    /* for new declarations cname may not exist yet; compute early */
    char *cname_owned = NULL;
    if (!cname || !cname[0] || strcmp(cname, mangled) == 0) {
        /* get_cname returns mangled if missing; for new decl use mangled_name result */
        cname_owned = ltng_strdup(cname ? cname : mangled);
        cname = cname_owned;
    }
    ObjSchema schema;
    if (!parse_object_literal_schema(lexer, table, cname, &schema, 1)) {
        objschema_free(&schema);
        free(cname_owned);
        return 0;
    }
    obj_register(cname, &schema);

    if (!is_assignment) {
        if (is_const) {
            symbol_table_add_locked(table, mangled, TYPE_OBJECT);
            symbol_table_set_const(table, mangled, 1);
        } else {
            symbol_table_add(table, mangled, TYPE_OBJECT);
        }
        cname = symbol_table_get_cname(table, mangled);
    } else {
        symbol_table_update(table, mangled, TYPE_OBJECT);
        cname = symbol_table_get_cname(table, mangled);
    }

    ASTNode *node = create_node((!is_assignment && is_const) ? NODE_CONST : (is_assignment ? NODE_SET : NODE_LET), cname, schema.default_val);
    node->var_type = TYPE_OBJECT;
    node->is_expr = 0;
    emit(node);
    objschema_free(&schema);
    free(cname_owned);
    return 1;
}

static int provably_incompatible_array_elem(VarType arr_et, int allowed_types, int is_locked, VarType arg_t, const char *arg_expr) {
    if (allowed_types) {
        /* If we know the arg type, enforce allowed-types mask. */
        if (arg_t == TYPE_INT || arg_t == TYPE_FLOAT || arg_t == TYPE_NUM || arg_t == TYPE_STRING || arg_t == TYPE_BOOL || arg_t == TYPE_CHAR || arg_t == TYPE_OBJECT || arg_t == TYPE_ARRAY) {
            if (!(allowed_types & (1 << (int)arg_t))) {
                /* allow numeric compatibility (int/float/num) */
                if ((arg_t == TYPE_INT || arg_t == TYPE_FLOAT || arg_t == TYPE_NUM) &&
                    ((allowed_types & (1 << TYPE_INT)) || (allowed_types & (1 << TYPE_FLOAT)) || (allowed_types & (1 << TYPE_NUM)))) return 0;
                return 1;
            }
        }
        /* Also reject string/char literals being coerced into non-string/char schema */
        {
            const char *p = arg_expr ? arg_expr : "";
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '"' && !(allowed_types & (1 << TYPE_STRING))) return 1;
            if (*p == '\'' && !(allowed_types & (1 << TYPE_CHAR))) return 1;
        }
        return 0;
    }
    /* No schema restriction: allow mixed transitions for unlocked/dynamic arrays.
       If the variable is locked, preserve inferred-homogeneous type safety. */
    if (!is_locked) return 0;
    if (arr_et != TYPE_INT && arr_et != TYPE_FLOAT && arr_et != TYPE_NUM && arr_et != TYPE_BOOL) return 0;
    if (arg_t == TYPE_CHAR) return 1;
    if (arg_t == TYPE_OBJECT || arg_t == TYPE_ARRAY) return 1;
    if (arg_t == TYPE_STRING) {
        const char *p = arg_expr ? arg_expr : "";
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '"') {
            const char *q = p + 1;
            size_t _bl = strlen(q);
            char *buf = (char*)malloc(_bl + 1); int bi = 0;
            if (!buf) return 1;
            while (*q && *q != '"') { buf[bi++] = *q++; }
            buf[bi] = 0;
            if (arr_et == TYPE_BOOL) {
                int _isbool = (strcmp(buf,"true")==0||strcmp(buf,"false")==0||strcmp(buf,"t")==0||strcmp(buf,"f")==0||strcmp(buf,"1")==0||strcmp(buf,"0")==0||strcmp(buf,"")==0);
                free(buf);
                return _isbool ? 0 : 1;
            }
            char *endp = NULL; strtod(buf, &endp);
            if (endp && endp != buf) { while (*endp == ' ' || *endp == '\t') endp++; if (*endp == 0) { free(buf); return 0; } }
            free(buf);
            return 1;
        }
    }
    return 0;
}

/* Parse and emit chained array methods (and scoped user-defined methods) on a known array variable.
   Called after copy/slice in let/set contexts, e.g. let b = a.copy().sort().reverse()
   target_src is the original source name (for UDM receiver construction),
   target_rm is the mangled name used for array method nodes. */
void emit_chained_methods_on_array_var(Lexer *lexer, SymbolTable *table,
                                               const char *target_src, const char *target_rm) {
    while (lexer_peek(lexer).type == TOKEN_DOT) {
        int saved_chain = lexer->current;
        lexer_next(lexer); /* consume . */
        Token mname = lexer_peek(lexer);
        if (!(mname.type == TOKEN_IDENT || token_is_name(mname))) {
            lexer->current = saved_chain;
            return;
        }
        lexer_next(lexer); /* consume method name */
        if (lexer_peek(lexer).type != TOKEN_LPAREN) {
            lexer->current = saved_chain;
            return;
        }

        int is_array_method = (strcmp(mname.value, "push") == 0 ||
                               strcmp(mname.value, "pop") == 0 ||
                               strcmp(mname.value, "insert") == 0 ||
                               strcmp(mname.value, "remove") == 0 ||
                               strcmp(mname.value, "sort") == 0 ||
                               strcmp(mname.value, "reverse") == 0 ||
                               strcmp(mname.value, "contains") == 0 ||
                               strcmp(mname.value, "indexof") == 0);

        if (is_array_method) {
            lexer_next(lexer); /* consume ( */
            if (strcmp(mname.value, "push") == 0) {
                char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                VarType arg_type = TYPE_NULL;
                if (lexer_peek(lexer).type == TOKEN_LBRACE) {
                    static int _push_obj_ctr = 0;
                    char *_tn = _ltng_cfmt("__push_obj_%d", ++_push_obj_ctr);
                    char *_tm = mangle_name_alloc(_tn ? _tn : "__push_obj");
                    free(_tn);
                    lexer_next(lexer); /* consume { */
                    parse_object_literal(lexer, table, _tm, 0, 0);
                    const char *_cn = symbol_table_get_cname(table, _tm);
                    SNPRINTF_FULL(arg_expr, (int){0}, "%s", _cn);
                    arg_type = TYPE_OBJECT;
                    free(_tm);
                } else {
                    arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                }
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after push argument");
                    skip_to_newline(lexer); return;
                }
                lexer_next(lexer);
                {
                    VarType cur_et0 = symbol_table_get_array_elem_type(table, target_rm);
                    int cur_at0 = symbol_table_get_array_allowed_types(table, target_rm);
                    if (provably_incompatible_array_elem(cur_et0, cur_at0, symbol_table_get_locked(table, target_rm), arg_type, arg_expr)) {
                        error_state_add(parser_errors, mname.line, mname.col, "Incompatible value type for locked array element");
                        skip_to_newline(lexer); return;
                    }
                    VarType cur_et = cur_et0;
                    VarType new_et = arg_type;
                    if (new_et == TYPE_CHAR || new_et == TYPE_NULL || new_et == TYPE_VOID || new_et == TYPE_STRING)
                        new_et = TYPE_NULL;
                    /* Keep TYPE_ARRAY/TYPE_OBJECT as trackable elem types for item 18 */
                    if (new_et == TYPE_NULL) cur_et = TYPE_NULL;
                    else if (cur_et == TYPE_NULL) cur_et = new_et;
                    else if (cur_et == new_et) { }
                    else if ((cur_et == TYPE_INT || cur_et == TYPE_FLOAT || cur_et == TYPE_NUM) &&
                             (new_et == TYPE_INT || new_et == TYPE_FLOAT || new_et == TYPE_NUM)) {
                        cur_et = (cur_et == TYPE_NUM || new_et == TYPE_NUM) ? TYPE_NUM : TYPE_FLOAT;
                    }
                    else cur_et = TYPE_NULL;
                    symbol_table_set_array_elem_type(table, target_rm, cur_et);
                }
                ASTNode *node = create_node(NODE_ARRAY_PUSH, (char *)target_rm, arg_expr);
                node->var_type = arg_type; node->is_expr = 1; emit(node);
            } else if (strcmp(mname.value, "insert") == 0) {
                char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256; if(idx_expr) idx_expr[0]=0;
                collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                if (lexer_peek(lexer).type != TOKEN_COMMA) {
                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ',' after insert index");
                    skip_to_newline(lexer); return;
                }
                lexer_next(lexer);
                char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                VarType arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after insert argument");
                    skip_to_newline(lexer); return;
                }
                lexer_next(lexer);
                {
                    VarType cur_et0 = symbol_table_get_array_elem_type(table, target_rm);
                    int cur_at0 = symbol_table_get_array_allowed_types(table, target_rm);
                    if (provably_incompatible_array_elem(cur_et0, cur_at0, symbol_table_get_locked(table, target_rm), arg_type, arg_expr)) {
                        error_state_add(parser_errors, mname.line, mname.col, "Incompatible value type for locked array element");
                        skip_to_newline(lexer); return;
                    }
                    VarType cur_et = cur_et0;
                    VarType new_et = arg_type;
                    if (new_et == TYPE_CHAR || new_et == TYPE_NULL || new_et == TYPE_VOID || new_et == TYPE_STRING)
                        new_et = TYPE_NULL;
                    /* Keep TYPE_ARRAY/TYPE_OBJECT as trackable elem types for item 18 */
                    if (new_et == TYPE_NULL) cur_et = TYPE_NULL;
                    else if (cur_et == TYPE_NULL) cur_et = new_et;
                    else if (cur_et == new_et) { }
                    else if ((cur_et == TYPE_INT || cur_et == TYPE_FLOAT || cur_et == TYPE_NUM) &&
                             (new_et == TYPE_INT || new_et == TYPE_FLOAT || new_et == TYPE_NUM)) {
                        cur_et = (cur_et == TYPE_NUM || new_et == TYPE_NUM) ? TYPE_NUM : TYPE_FLOAT;
                    }
                    else cur_et = TYPE_NULL;
                    symbol_table_set_array_elem_type(table, target_rm, cur_et);
                }
                ASTNode *node = create_node(NODE_ARRAY_INSERT, (char *)target_rm, idx_expr);
                { free(node->array_index); node->array_index = ltng_strdup(arg_expr); }
                node->var_type = arg_type; node->is_expr = 1; emit(node);
            } else if (strcmp(mname.value, "remove") == 0) {
                char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256; if(idx_expr) idx_expr[0]=0;
                collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after remove index");
                    skip_to_newline(lexer); return;
                }
                lexer_next(lexer);
                ASTNode *node = create_node(NODE_ARRAY_REMOVE, (char *)target_rm, idx_expr);
                node->var_type = TYPE_STRING; node->is_expr = 1; emit(node);
            } else if (strcmp(mname.value, "sort") == 0) {
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after sort");
                    skip_to_newline(lexer); return;
                }
                lexer_next(lexer);
                ASTNode *node = create_node(NODE_ARRAY_SORT, (char *)target_rm, "");
                node->var_type = TYPE_STRING; node->is_expr = 1; emit(node);
            } else if (strcmp(mname.value, "reverse") == 0) {
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after reverse");
                    skip_to_newline(lexer); return;
                }
                lexer_next(lexer);
                ASTNode *node = create_node(NODE_ARRAY_REVERSE, (char *)target_rm, "");
                node->var_type = TYPE_STRING; node->is_expr = 1; emit(node);
            } else if (strcmp(mname.value, "pop") == 0) {
                if (lexer_peek(lexer).type == TOKEN_RPAREN) {
                    lexer_next(lexer);
                    ASTNode *node = create_node(NODE_ARRAY_POP, (char *)target_rm, "");
                    node->var_type = TYPE_STRING; node->is_expr = 1; emit(node);
                } else {
                    char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256; if(idx_expr) idx_expr[0]=0;
                    collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                        error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after pop index");
                        skip_to_newline(lexer); return;
                    }
                    lexer_next(lexer);
                    ASTNode *node = create_node(NODE_ARRAY_POP, (char *)target_rm, idx_expr);
                    node->var_type = TYPE_STRING; node->is_expr = 1; emit(node);
                }
            } else {
                /* contains / indexof as statements - result discarded */
                if (lexer_peek(lexer).type == TOKEN_RPAREN) {
                    lexer_next(lexer);
                } else {
                    char *dummy = (char*)malloc(256); int dummy_cap256 = 256; if(dummy) dummy[0]=0;
                    collect_expression(lexer, table, &dummy, &dummy_cap256, 1, 0, NULL, NULL, NULL, NULL);
                    if (lexer_peek(lexer).type == TOKEN_RPAREN) lexer_next(lexer);
                }
            }
        } else if (is_function_name_scoped(table, mname.value)) {
            /* Chained user-defined method on target */
            lexer_next(lexer); /* consume ( */
            ASTNode *recv = create_node(NODE_PARAM, "", "");
            if (symbol_table_has(table, target_rm)) {
                recv->is_variable = 1;
                { free(recv->value); recv->value = ltng_strdup(target_rm); }
                recv->var_type = symbol_table_get(table, target_rm);
            } else if (symbol_table_has(table, target_src)) {
                recv->is_variable = 1;
                { free(recv->value); recv->value = ltng_strdup(target_src); }
                recv->var_type = symbol_table_get(table, target_src);
            } else {
                recv->is_expr = 1;
                { free(recv->value); recv->value = ltng_strdup(target_src); }
                recv->var_type = TYPE_NULL;
            }
            ASTNode *call = parse_call_node(lexer, table, mname.value, mname.line, mname.col, recv);
            emit(call);
        } else {
            lexer->current = saved_chain;
            return;
        }
    }
}



void parse_let(Lexer *lexer, SymbolTable *table) {
    Token let_tok = lexer_next(lexer);

    /* Phase 2: declarations are allowed in control-flow and nested blocks */

    Token name = lexer_next(lexer);
    if (!token_is_name(name)) {
        error_state_add(parser_errors, let_tok.line, let_tok.col + 4,
            "Expected variable name after 'let'");
        skip_to_newline(lexer);
        return;
    }

    if (is_ltng_reserved(name.value)) {
        error_state_add(parser_errors, name.line, name.col,
            "Cannot use reserved word as variable name");
        skip_to_newline(lexer);
        return;
    }

    char *mangled = mangle_name_alloc(name.value);
    SymbolTable *root = table;
    while (root->parent) root = root->parent;

    if (symbol_table_has_local(table, mangled)) {
        error_state_add(parser_errors, name.line, name.col,
            "Variable already declared in this scope");
        while (lexer->current < lexer->count) {
            Token _t = lexer_peek(lexer);
            if (_t.type == TOKEN_NEWLINE || _t.type == TOKEN_EOF || _t.type == TOKEN_RBRACE) break;
            lexer_next(lexer);
        }
        return;
    }
    if (table->parent != NULL && ltng_global_let_name_exists(mangled)) {
        error_state_add(parser_errors, name.line, name.col,
            "Cannot redeclare global variable in local scope");
        while (lexer->current < lexer->count) {
            Token _t = lexer_peek(lexer);
            if (_t.type == TOKEN_NEWLINE || _t.type == TOKEN_EOF || _t.type == TOKEN_RBRACE) break;
            lexer_next(lexer);
        }
        return;
    }
    if (symbol_table_is_const(root, mangled)) {
        error_state_add(parser_errors, name.line, name.col,
            "Cannot redefine const");
        skip_to_newline(lexer);
        return;
    }
    ltng_register_decl_name(mangled);
    if (table->parent == NULL) ltng_register_global_let_name(mangled);

    /* Check for bare 'let x' (no assignment) - creates a null variable */
    if (lexer_peek(lexer).type == TOKEN_NEWLINE ||
        lexer_peek(lexer).type == TOKEN_EOF ||
        lexer_peek(lexer).type == TOKEN_RBRACE) {
        symbol_table_add_locked(table, mangled, TYPE_NULL);
        const char *cname = symbol_table_get_cname(table, mangled);
        ASTNode *node = create_node(NODE_LET, cname, "");
        node->var_type = TYPE_NULL;
        node->is_expr = 0;
        emit(node);
        return;
    }

    Token equals = lexer_next(lexer);
    if (equals.type != TOKEN_EQUALS) {
        error_state_add(parser_errors, name.line, name.col,
            "Expected '=' after variable name");
        skip_to_newline(lexer);
        return;
    }

    /* anonymous function expression: let f = function(params) { ... } */
    if (lexer_peek(lexer).type == TOKEN_FUNCTION) {
        Token after_fn = lexer->tokens[lexer->current + 1];
        if (after_fn.type == TOKEN_LPAREN) {
            ASTNode *fn = parse_function(lexer, table, g_enclosing_cname);
            if (fn && g_program_ref) {
                fn->next = g_program_ref->functions;
                g_program_ref->functions = fn;
            }
            symbol_table_add(table, mangled, TYPE_STRING);
            symbol_table_set_func_ref(table, mangled, fn ? fn->name : "", -1);
            if (fn) {
                int pc = 0;
                for (ASTNode *p = fn->params; p; p = p->next) pc++;
                symbol_table_set_func_ref(table, mangled, fn->name, pc);
            }
            const char *cname = symbol_table_get_cname(table, mangled);
            char *fval = (char*)malloc(256); if(fval) fval[0]=0;
            if (fn && fn->capture_count > 0) {
                char *expr = (char*)malloc(256); if(expr) expr[0]=0;
                SNPRINTF_FULL(expr, (int){0}, "\"%s\"", fn->name);
                for (int ci = 0; ci < fn->capture_count; ci++) {
                    char *tmp = (char*)malloc(256); if(tmp) tmp[0]=0;
                    SNPRINTF_FULL(tmp, (int){0}, "_ltng_add_sn(_ltng_add_sn(%s,\"\\001\"),_ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s)))", expr, fn->captures[ci]);
                    SNPRINTF_FULL(expr, (int){0}, "%s", tmp);
                }
                SNPRINTF_FULL(fval, (int){0}, "%s", expr);
            } else {
                SNPRINTF_FULL(fval, (int){0}, "\"%s\"", fn ? fn->name : "");
            }
            ASTNode *node = create_node(NODE_LET, cname, fval);
            node->var_type = TYPE_STRING;
            node->is_expr = 1;
            emit(node);
            return;
        }
    }

    /* named function reference: let f = someFunc */
    if (lexer_peek(lexer).type == TOKEN_IDENT) {
        Token fnref_tok = lexer_peek(lexer);
        Token after_fnref = (lexer->current + 1 < lexer->count) ? lexer->tokens[lexer->current + 1] : fnref_tok;
        if (after_fnref.type == TOKEN_NEWLINE || after_fnref.type == TOKEN_EOF ||
            after_fnref.type == TOKEN_RBRACE) {
            char *mangled_ref = mangle_name_alloc(fnref_tok.value);
            int is_var = symbol_table_has(table, mangled_ref) || symbol_table_has(table, fnref_tok.value);
            char *ref_cname = NULL; int ref_pc = -1;
            if (!is_var && resolve_func_ref_info(table, fnref_tok.value, &ref_cname, &ref_pc)) {
                lexer_next(lexer);
                symbol_table_add(table, mangled, TYPE_STRING);
                symbol_table_set_func_ref(table, mangled, ref_cname, ref_pc);
                const char *cname = symbol_table_get_cname(table, mangled);
                ASTNode *_rfn = find_function_ast_by_name(ref_cname);
                char *fval = (char*)malloc(256); if(fval) fval[0]=0;
                if (_rfn && _rfn->capture_count > 0) {
                    SNPRINTF_FULL(fval, (int){0}, "\"%s\"", ref_cname);
                    for (int _ci = 0; _ci < _rfn->capture_count; _ci++) {
                        char *_old = fval;
                        fval = _ltng_cfmt("_ltng_add_sn(_ltng_add_sn(%s,\"\\001\"),_ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s)))", _old ? _old : "\"\"", _rfn->captures[_ci]);
                        free(_old);
                    }
                } else {
                    SNPRINTF_FULL(fval, (int){0}, "\"%s\"", ref_cname);
                }
                ASTNode *node = create_node(NODE_LET, cname, fval);
                node->var_type = TYPE_STRING;
                node->is_expr = 1;
                emit(node);
                return;
            }
        }
    }

    /* object literal */
    if (lexer_peek(lexer).type == TOKEN_LBRACE) {
        lexer_next(lexer); /* consume { */
        parse_object_literal(lexer, table, mangled, 0, 0);
        return;
    }

    /* array literal: let x = [1,2,3] or [[1,2],[3,4]] */
    if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
        int _al_saved = lexer->current;
        lexer_next(lexer); /* consume [ */
        ASTNode *arr = create_node(NODE_ARRAY_LIT, mangled, "");
        if (!parse_array_literal(lexer, table, arr)) {
            error_state_add(parser_errors, let_tok.line, let_tok.col,
                "Invalid array literal");
            skip_to_newline(lexer);
            return;
        }
        Token _al_next = lexer_peek(lexer);
        if (_al_next.type == TOKEN_DOT || _al_next.type == TOKEN_LBRACKET) {
            /* Postfix on array literal (e.g. [1,2,3].copy(), [1,2,3][0]) - fall through to general expr path */
            free_node_list(arr);
            lexer->current = _al_saved;
        } else {
            symbol_table_add(table, mangled, TYPE_ARRAY);
            symbol_table_set_array_dims(table, mangled, arr->array_dim_count, arr->array_dims);
            symbol_table_set_array_elem_type(table, mangled, arr->array_elem_type); symbol_table_set_array_allowed_types(table, mangled, arr->array_allowed_types);
            const char *cname = symbol_table_get_cname(table, mangled);
            ASTNode *node = create_node(NODE_LET, cname, arr->value);
            node->var_type = TYPE_ARRAY;
            node->array_dim_count = arr->array_dim_count;
            node->array_dims = malloc(arr->array_dim_count * sizeof(int));
            for (int d = 0; d < arr->array_dim_count; d++) {
                node->array_dims[d] = arr->array_dims[d];
            }
            node->array_elem_count = arr->array_elem_count;
            node->array_elem_type = arr->array_elem_type; node->array_allowed_types = arr->array_allowed_types;
            node->is_expr = 0;
            emit(node);
            free_node_list(arr);
            return;
        }
    }

    /* let b = a        (array copy/alias)
       let b = a.copy() (array copy via method)
       let b = a.slice(s, e) (array slice via method) */
    {
        Token src_tok = lexer_peek(lexer);
        if (src_tok.type == TOKEN_IDENT && !is_type_keyword(src_tok.value) && !is_bool_value(src_tok.value)) {
            char *sm = mangle_name_alloc(src_tok.value);
            if (symbol_table_has(table, sm) && symbol_table_get(table, sm) == TYPE_ARRAY) {
                Token n2 = lexer->tokens[lexer->current + 1];
                if (n2.type == TOKEN_NEWLINE || n2.type == TOKEN_EOF || n2.type == TOKEN_RBRACE) {
                    /* let b = a - plain alias/copy */
                    lexer_next(lexer); /* consume src ident */
                    const char *scname = symbol_table_get_cname(table, sm);
                    int *src_dims = NULL; int src_dim_count = 0;
                    if (symbol_table_get_array_dims(table, sm, &src_dims, &src_dim_count))
                        symbol_table_set_array_dims(table, mangled, src_dim_count, src_dims);
                    symbol_table_add(table, mangled, TYPE_ARRAY);
                    if (src_dim_count > 0) symbol_table_set_array_dims(table, mangled, src_dim_count, src_dims);
                    symbol_table_set_array_elem_type(table, mangled, symbol_table_get_array_elem_type(table, sm));
                    const char *dcname = symbol_table_get_cname(table, mangled);
                    /* Emit alias (shared reference) */
                    ASTNode *cp = create_node(NODE_ARRAY_COPY, dcname, (char *)scname);
                    cp->is_expr = 1; cp->is_alias = 1; cp->array_elem_count = -1;
                    cp->var_type = TYPE_ARRAY;
                    emit(cp);
                    return;
                } else if (n2.type == TOKEN_DOT) {
                    Token n3 = lexer->tokens[lexer->current + 2];
                    if ((n3.type == TOKEN_IDENT || token_is_name(n3)) &&
                        strcmp(n3.value, "copy") == 0) {
                        /* let b = a.copy() */
                        lexer_next(lexer); /* consume src ident */
                        lexer_next(lexer); /* consume . */
                        lexer_next(lexer); /* consume copy */
                        if (lexer_peek(lexer).type != TOKEN_LPAREN) {
                            error_state_add(parser_errors, n3.line, n3.col,
                                "Expected '(' after 'copy'");
                            skip_to_newline(lexer);
                            return;
                        }
                        lexer_next(lexer); /* consume ( */
                        if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                            error_state_add(parser_errors, lexer_peek(lexer).line,
                                lexer_peek(lexer).col, "Expected ')' after 'copy()'");
                            skip_to_newline(lexer);
                            return;
                        }
                        lexer_next(lexer); /* consume ) */
                        const char *scname = symbol_table_get_cname(table, sm);
                        int *src_dims2 = NULL; int src_dim_count2 = 0;
                        if (symbol_table_get_array_dims(table, sm, &src_dims2, &src_dim_count2))
                            symbol_table_set_array_dims(table, mangled, src_dim_count2, src_dims2);
                        symbol_table_add(table, mangled, TYPE_ARRAY);
                        if (src_dim_count2 > 0) symbol_table_set_array_dims(table, mangled, src_dim_count2, src_dims2);
                        symbol_table_set_array_elem_type(table, mangled, symbol_table_get_array_elem_type(table, sm));
                        const char *dcname = symbol_table_get_cname(table, mangled);
                        ASTNode *node = create_node(NODE_LET, dcname, "");
                        node->var_type = TYPE_ARRAY;
                        node->array_elem_type = symbol_table_get_array_elem_type(table, sm); node->array_allowed_types = symbol_table_get_array_allowed_types(table, sm);
                        node->is_expr = 0;
                        emit(node);
                        ASTNode *cp = create_node(NODE_ARRAY_COPY, dcname, (char *)scname);
                        cp->is_expr = 1;
                        emit(cp);
                        /* Support chaining: let b = a.copy().sort().reverse() */
                        emit_chained_methods_on_array_var(lexer, table, name.value, mangled);
                        return;
                    } else if ((n3.type == TOKEN_IDENT || token_is_name(n3)) &&
                               strcmp(n3.value, "slice") == 0) {
                        /* let b = a.slice(s, e) */
                        lexer_next(lexer); /* consume src ident */
                        lexer_next(lexer); /* consume . */
                        lexer_next(lexer); /* consume slice */
                        if (lexer_peek(lexer).type != TOKEN_LPAREN) {
                            error_state_add(parser_errors, n3.line, n3.col,
                                "Expected '(' after 'slice'");
                            skip_to_newline(lexer);
                            return;
                        }
                        lexer_next(lexer); /* consume ( */
                        char *start_expr = (char*)malloc(256); int start_expr_cap256 = 256; if(start_expr) start_expr[0]=0;
                        collect_expression(lexer, table, &start_expr, &start_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                        if (lexer_peek(lexer).type != TOKEN_COMMA) {
                            error_state_add(parser_errors, lexer_peek(lexer).line,
                                lexer_peek(lexer).col, "Expected ',' after slice start");
                            skip_to_newline(lexer);
                            return;
                        }
                        lexer_next(lexer); /* consume , */
                        char *end_expr = (char*)malloc(256); int end_expr_cap256 = 256; if(end_expr) end_expr[0]=0;
                        collect_expression(lexer, table, &end_expr, &end_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                        if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                            error_state_add(parser_errors, lexer_peek(lexer).line,
                                lexer_peek(lexer).col, "Expected ')' after slice end");
                            skip_to_newline(lexer);
                            return;
                        }
                        lexer_next(lexer); /* consume ) */
                        const char *scname = symbol_table_get_cname(table, sm);
                        symbol_table_add(table, mangled, TYPE_ARRAY);
                        symbol_table_set_array_elem_type(table, mangled, symbol_table_get_array_elem_type(table, sm));
                        const char *dcname = symbol_table_get_cname(table, mangled);
                        ASTNode *node = create_node(NODE_LET, dcname, "");
                        node->var_type = TYPE_ARRAY;
                        node->array_elem_type = symbol_table_get_array_elem_type(table, sm); node->array_allowed_types = symbol_table_get_array_allowed_types(table, sm);
                        node->is_expr = 0;
                        emit(node);
                        /* Build slice range string "start,end" */
                        char *slrange = (char*)malloc(256); if(slrange) slrange[0]=0;
                        SNPRINTF_FULL(slrange, (int){0}, "%s,%s", start_expr, end_expr);
                        ASTNode *sl = create_node(NODE_ARRAY_SLICE, dcname, (char *)scname);
                        { free(sl->array_index); sl->array_index = ltng_strdup(slrange); }
                        sl->is_expr = 1;
                        emit(sl);
                        /* Support chaining: let b = a.slice(1,3).sort() */
                        emit_chained_methods_on_array_var(lexer, table, name.value, mangled);
                        return;
                    }
                }
            }
        }
    }

    /* let x = make().copy()/slice(...) where make() returns TYPE_ARRAY.
       The general expr path stringifies array-returning call chains via
       append_immediate_call_chains, losing array-ness. Handle the common
       case where the chain ends in an array-producing copy/slice. */
    {
        Token _ac = lexer_peek(lexer);
        if ((_ac.type == TOKEN_IDENT || token_is_name(_ac)) && is_callable_ident(table, _ac.value) &&
            lexer->current + 1 < lexer->count && lexer->tokens[lexer->current + 1].type == TOKEN_LPAREN) {
            char *_ac_fm = NULL;
            if (!is_function_name_scoped(table, _ac.value) &&
                symbol_table_get_func_ref(table, _ac.value, &_ac_fm, &(int){0})) {
                /* use _ac_fm */
            } else {
                char *_rn = resolve_func_name(table, _ac.value);
                _ac_fm = _rn ? _rn : mangle_name_alloc(_ac.value);
            }
            VarType _ac_rt = infer_function_return_type(_ac_fm ? _ac_fm : "");
            if (_ac_rt == TYPE_ARRAY) {
                int _ac_saved = lexer->current;
                /* parse call */
                lexer_next(lexer); /* name */
                lexer_next(lexer); /* ( */
                ASTNode *_ac_call = parse_call_node(lexer, table, _ac.value, _ac.line, _ac.col, NULL);
                char *_ac_cexpr = (char*)malloc(256); int _ac_cexpr_cap256 = 256; if(_ac_cexpr) _ac_cexpr[0]=0;
                build_call_cexpr(_ac_call, &_ac_cexpr, &_ac_cexpr_cap256, table);
                /* expect .copy() or .slice(...) producing array */
                Token _ac_dot = lexer_peek(lexer);
                if (_ac_dot.type == TOKEN_DOT) {
                    int _ac_sd = lexer->current;
                    lexer_next(lexer);
                    Token _ac_mn = lexer_next(lexer);
                    if ((token_is_name(_ac_mn)) && (strcmp(_ac_mn.value,"copy")==0 || strcmp(_ac_mn.value,"slice")==0) &&
                        lexer_peek(lexer).type == TOKEN_LPAREN) {
                        lexer_next(lexer); /* ( */
                        char *_ac_se=NULL,*_ac_ee=NULL;
                        if (strcmp(_ac_mn.value,"slice")==0) {
                            _ac_se=(char*)malloc(256); int _ac_se_cap256 = 256; if(_ac_se)_ac_se[0]=0;
                            collect_expression(lexer,table,&_ac_se,&_ac_se_cap256,1,1,NULL,NULL,NULL,NULL);
                            if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                            _ac_ee=(char*)malloc(256); int _ac_ee_cap256 = 256; if(_ac_ee)_ac_ee[0]=0;
                            collect_expression(lexer,table,&_ac_ee,&_ac_ee_cap256,1,0,NULL,NULL,NULL,NULL);
                        }
                        if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                        Token _ac_end = lexer_peek(lexer);
                        /* only handle when chain ends here as array */
                        if (_ac_end.type == TOKEN_NEWLINE || _ac_end.type == TOKEN_EOF || _ac_end.type == TOKEN_RBRACE) {
                            /* Build: unpack call result to temp, then copy/slice to target */
                            static int _ac_id=0; _ac_id++;
                            char *_ac_tmpn = _ltng_cfmt("__ac_let%d", _ac_id);
                            char *_ac_tmpm = mangle_name_alloc(_ac_tmpn); free(_ac_tmpn);
                            symbol_table_add(table, _ac_tmpm, TYPE_ARRAY);
                            VarType _ac_et = TYPE_NULL; int _ac_et_allowed = 0;
                            if (infer_function_array_elem_type(_ac_fm, &_ac_et, &_ac_et_allowed))
                                symbol_table_set_array_elem_type(table, _ac_tmpm, _ac_et);
                            else
                                symbol_table_set_array_elem_type(table, _ac_tmpm, TYPE_NULL);
                            if (_ac_et_allowed) symbol_table_set_array_allowed_types(table, _ac_tmpm, _ac_et_allowed);
                            const char *_ac_tc = symbol_table_get_cname(table, _ac_tmpm);
                            ASTNode *_ac_let = create_node(NODE_LET, _ac_tc, _ac_cexpr);
                            _ac_let->var_type = TYPE_ARRAY; _ac_let->is_expr = 1; _ac_let->array_elem_count = 0;
                            emit(_ac_let);
                            /* target */
                            symbol_table_add(table, mangled, TYPE_ARRAY);
                            symbol_table_set_array_elem_type(table, mangled, _ac_et);
                            if (_ac_et_allowed) symbol_table_set_array_allowed_types(table, mangled, _ac_et_allowed);
                            const char *_ac_dc = symbol_table_get_cname(table, mangled);
                            ASTNode *_ac_dlet = create_node(NODE_LET, _ac_dc, "");
                            _ac_dlet->var_type = TYPE_ARRAY; _ac_dlet->array_elem_type = _ac_et; _ac_dlet->is_expr = 0;
                            emit(_ac_dlet);
                            ASTNode *_ac_cp = create_node(strcmp(_ac_mn.value,"copy")==0?NODE_ARRAY_COPY:NODE_ARRAY_SLICE, _ac_dc, (char*)_ac_tc);
                            if (strcmp(_ac_mn.value,"slice")==0) { char *_idx2=_ltng_cfmt("%s,%s",_ac_se?_ac_se:"0",_ac_ee?_ac_ee:"0"); free(_ac_cp->array_index); _ac_cp->array_index=_idx2?_idx2:ltng_strdup("0,0"); }
                            _ac_cp->var_type=TYPE_ARRAY; _ac_cp->array_elem_type=_ac_et; _ac_cp->is_expr=1;
                            emit(_ac_cp);
                            free(_ac_se); free(_ac_ee); free(_ac_cexpr); free(_ac_fm);
                            return;
                        }
                        free(_ac_se); free(_ac_ee);
                    }
                    lexer->current = _ac_sd;
                }
                /* restore if not handled */
                free(_ac_cexpr);
                lexer->current = _ac_saved;
            }
            free(_ac_fm);
        }
    }

    Token next = lexer_peek(lexer);
    VarType vtype;
    Token value = {0};

    Token next2 = lexer->tokens[lexer->current + 1];
    int is_type_conv_call = (next.type == TOKEN_IDENT && is_type_conversion(next.value) &&
                             next2.type == TOKEN_LPAREN);

    int dtype_decl = 0;
    if (next.type == TOKEN_IDENT && is_type_keyword(next.value) && !is_type_conv_call) {
        Token type_tok = lexer_next(lexer);
        vtype = type_keyword_to_vartype(type_tok.value);

        Token peek_val = lexer_peek(lexer);
        if (peek_val.type == TOKEN_NEWLINE || peek_val.type == TOKEN_EOF || peek_val.type == TOKEN_RBRACE) {
            /* Type declaration without value - init to default (kept locked by default) */
            dtype_decl = 1;
            switch (vtype) {
                case TYPE_INT: value.type = TOKEN_INT_LIT; free(value.value); value.value = ltng_strdup("0"); break;
                case TYPE_FLOAT: value.type = TOKEN_INT_LIT; free(value.value); value.value = ltng_strdup("0"); break;
                case TYPE_NUM: value.type = TOKEN_INT_LIT; free(value.value); value.value = ltng_strdup("0"); break;
                case TYPE_STRING: value.type = TOKEN_STRING; free(value.value); value.value = ltng_strdup(""); break;
                case TYPE_CHAR: value.type = TOKEN_STRING; free(value.value); value.value = ltng_strdup(""); break;
                case TYPE_BOOL: value.type = TOKEN_INT_LIT; free(value.value); value.value = ltng_strdup("false"); break;
                case TYPE_OBJECT: value.type = TOKEN_STRING; free(value.value); value.value = ltng_strdup(""); break;
                case TYPE_ARRAY: value.type = TOKEN_STRING; free(value.value); value.value = ltng_strdup(""); break;
                case TYPE_NULL:
                default: value.type = TOKEN_INT_LIT; free(value.value); value.value = ltng_strdup("0"); break;
            }
            value.line = let_tok.line;
            value.col = equals.col;
        } else {
            error_state_add(parser_errors, type_tok.line, type_tok.col,
                "Cannot assign a value with a type declaration");
            skip_to_newline(lexer);
            return;
        }
    } else if (is_type_conv_call) {
        /* Type conversion call: let x = int("3.14") */
        /* Detect if sole conversion call: conv(arg) followed by end-of-statement */
        int sole_conv = 0;
        {
            int i = lexer->current + 2; /* after conv and '(' */
            int depth = 1;
            while (i < lexer->count && depth > 0) {
                TokenType tt = lexer->tokens[i].type;
                if (tt == TOKEN_LPAREN) depth++;
                else if (tt == TOKEN_RPAREN) { depth--; if (depth == 0) { i++; break; } }
                else if (tt == TOKEN_NEWLINE || tt == TOKEN_EOF) { depth = -1; break; }
                i++;
            }
            if (depth == 0) {
                /* end-of-statement after conversion call means sole RHS */
                if (i >= lexer->count) sole_conv = 1;
                else {
                    TokenType tt = lexer->tokens[i].type;
                    if (tt == TOKEN_NEWLINE || tt == TOKEN_EOF || tt == TOKEN_RBRACE) sole_conv = 1;
                }
            }
        }
        if (sole_conv) {
            Token conv = lexer_next(lexer); /* conversion name */
            lexer_next(lexer); /* ( */
            /* Collect full argument for complex cases */
            int inner_raw_cap = 256;
            char *inner_raw = (char*)calloc(1, inner_raw_cap);
            int irpos = 0, depth = 1;
            int arg_start = lexer->current;
            while (lexer->current < lexer->count && depth > 0) {
                Token itok = lexer_peek(lexer);
                if (itok.type == TOKEN_LPAREN) depth++;
                else if (itok.type == TOKEN_RPAREN) { depth--; if (depth == 0) break; }
                else if (itok.type == TOKEN_NEWLINE || itok.type == TOKEN_EOF) break;
                itok = lexer_next(lexer);
                token_append_source(&inner_raw, &irpos, &inner_raw_cap, itok);
            }
            while (irpos > 0 && (inner_raw[irpos-1] == ' ' || inner_raw[irpos-1] == '\t')) irpos--;
            inner_raw[irpos] = '\0';
            int arg_end = lexer->current;
            if (lexer->current < lexer->count && lexer_peek(lexer).type == TOKEN_RPAREN) {
                lexer_next(lexer); /* consume ) */
            }
            Token arg = lexer->tokens[arg_start];
            int arg_tok_count = arg_end - arg_start;
            char *expr = (char*)malloc(256); if(expr) SNPRINTF_FULL(expr, (int){0}, "%s", "0");
            VarType expr_type = TYPE_STRING;
            int handled = 0;
            /* Simple argument: single literal or identifier */
            if (arg_tok_count == 1 && (arg.type == TOKEN_STRING || arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT ||
                 arg.type == TOKEN_CHAR || arg.type == TOKEN_IDENT)) {
                handled = 1;
                if (arg.type == TOKEN_STRING && strstr(arg.value, "{(") != NULL) handled = 0;
                if (handled) {
                if (arg.type == TOKEN_STRING && (strcmp(conv.value, "toint") == 0 || strcmp(conv.value, "int") == 0 || strcmp(conv.value, "tofloat") == 0 || strcmp(conv.value, "float") == 0 || strcmp(conv.value, "tonum") == 0 || strcmp(conv.value, "num") == 0)) {
                    const char *sv = arg.value; int slen = (int)strlen(sv), ok = 0;
                    if (slen > 0) { int k=0; if(sv[k]=='+'||sv[k]=='-') k++; int digits=0,dot=0,valid=1; for(;k<slen;k++){ if(sv[k]>='0'&&sv[k]<='9') digits=1; else if(sv[k]=='.'&&!dot) dot=1; else {valid=0;break;} } if(valid&&digits) ok=1; }
                    if (!ok) { char *msg = _ltng_cfmt("Invalid conversion: cannot convert \"%s\" with %s", sv, conv.value); error_state_add(parser_errors, conv.line, conv.col, msg ? msg : ""); free(msg); }
                }
                if (strcmp(conv.value, "toint") == 0 || strcmp(conv.value, "int") == 0) {
                    expr_type = TYPE_INT;
                    if (arg.type == TOKEN_STRING) SNPRINTF_FULL(expr, (int){0}, "(long long)atoll(\"%s\")", arg.value);
                    else if (arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT) SNPRINTF_FULL(expr, (int){0}, "%lld", (long long)atoll(arg.value));
                    else if (arg.type == TOKEN_CHAR) SNPRINTF_FULL(expr, (int){0}, "%lld", (long long)(unsigned char)arg.value[0]);
                    else if (arg.type == TOKEN_IDENT && is_bool_value(arg.value)) SNPRINTF_FULL(expr, (int){0}, "%d", (strcmp(arg.value,"true")==0||strcmp(arg.value,"t")==0)?1:0);
                    else { char *m = mangle_name_alloc(arg.value); if(symbol_table_has(table,m)) SNPRINTF_FULL(expr, (int){0},"(long long)atoll(%s)", symbol_table_get_cname(table,m)); else SNPRINTF_FULL(expr, (int){0},"0"); }
                } else if (strcmp(conv.value, "tofloat") == 0 || strcmp(conv.value, "float") == 0) {
                    expr_type = TYPE_FLOAT;
                    if (arg.type == TOKEN_STRING) SNPRINTF_FULL(expr, (int){0}, "(double)atof(\"%s\")", arg.value);
                    else if (arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT) SNPRINTF_FULL(expr, (int){0}, "%.17g", atof(arg.value));
                    else if (arg.type == TOKEN_IDENT && is_bool_value(arg.value)) SNPRINTF_FULL(expr, (int){0}, "%d.0", (strcmp(arg.value,"true")==0||strcmp(arg.value,"t")==0)?1:0);
                    else { char *m = mangle_name_alloc(arg.value); if(symbol_table_has(table,m)) SNPRINTF_FULL(expr, (int){0},"(double)atof(%s)", symbol_table_get_cname(table,m)); else SNPRINTF_FULL(expr, (int){0},"0.0"); }
                } else if (strcmp(conv.value, "tonum") == 0 || strcmp(conv.value, "num") == 0) {
                    expr_type = TYPE_NUM;
                    if (arg.type == TOKEN_STRING) SNPRINTF_FULL(expr, (int){0}, "(double)atof(\"%s\")", arg.value);
                    else if (arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT) SNPRINTF_FULL(expr, (int){0}, "%.17g", atof(arg.value));
                    else if (arg.type == TOKEN_IDENT && is_bool_value(arg.value)) SNPRINTF_FULL(expr, (int){0}, "%d.0", (strcmp(arg.value,"true")==0||strcmp(arg.value,"t")==0)?1:0);
                    else { char *m = mangle_name_alloc(arg.value); if(symbol_table_has(table,m)) SNPRINTF_FULL(expr, (int){0},"(double)atof(%s)", symbol_table_get_cname(table,m)); else SNPRINTF_FULL(expr, (int){0},"0.0"); }
                } else if (strcmp(conv.value, "tobool") == 0 || strcmp(conv.value, "bool") == 0) {
                    if (arg.type == TOKEN_IDENT && !is_bool_value(arg.value)) {
                        handled = 0; /* runtime variable: handle below */
                    } else {
                        expr_type = TYPE_BOOL;
                        if (arg.type == TOKEN_STRING) {
                            int is_false = (arg.value[0]=='\0' || strcmp(arg.value,"0")==0 || strcmp(arg.value,"false")==0 || strcmp(arg.value,"f")==0);
                            SNPRINTF_FULL(expr, (int){0},"%s", is_false?"false":"true");
                        } else if (arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT) {
                            SNPRINTF_FULL(expr, (int){0},"%s", (atof(arg.value)!=0.0)?"true":"false");
                        } else if (arg.type == TOKEN_IDENT && is_bool_value(arg.value)) {
                            SNPRINTF_FULL(expr, (int){0},"%s", (strcmp(arg.value,"true")==0||strcmp(arg.value,"t")==0)?"true":"false");
                        } else {
                            SNPRINTF_FULL(expr, (int){0},"false");
                        }
                    }
                } else if (strcmp(conv.value, "tostring") == 0 || strcmp(conv.value, "string") == 0) {
                    expr_type = TYPE_STRING;
                    if (arg.type == TOKEN_STRING || arg.type == TOKEN_CHAR) {
                        int p = 0;
                        expr[p++] = '"';
                        for (const char *sp = arg.value; *sp && p < (int)65533; sp++) {
                            unsigned char c = (unsigned char)*sp;
                            if (c=='\\') { expr[p++]='\\'; expr[p++]='\\'; }
                            else if (c=='"') { expr[p++]='\\'; expr[p++]='"'; }
                            else if (c=='\n') { expr[p++]='\\'; expr[p++]='n'; }
                            else if (c=='\t') { expr[p++]='\\'; expr[p++]='t'; }
                            else if (c=='\r') { expr[p++]='\\'; expr[p++]='r'; }
                            else expr[p++] = c;
                        }
                        expr[p++] = '"'; expr[p] = '\0';
                    } else if (arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT) SNPRINTF_FULL(expr, (int){0},"\"%s\"", arg.value);
                    else if (arg.type == TOKEN_IDENT && is_bool_value(arg.value)) SNPRINTF_FULL(expr, (int){0},"\"%s\"", (strcmp(arg.value,"true")==0||strcmp(arg.value,"t")==0)?"true":"false");
                    else { char *m = mangle_name_alloc(arg.value); if(symbol_table_has(table,m)) SNPRINTF_FULL(expr, (int){0},"%s", symbol_table_get_cname(table,m)); else SNPRINTF_FULL(expr, (int){0},"\"\""); }
                } else { /* tochar/char */
                    expr_type = TYPE_CHAR;
                    if (arg.type == TOKEN_STRING) {
                        unsigned char ch = (unsigned char)(arg.value[0]?arg.value[0]:0);
                        if (arg.value[0]=='\\' && arg.value[1]) SNPRINTF_FULL(expr, (int){0},"\"\\%c\"", arg.value[1]);
                        else if (ch=='\n') SNPRINTF_FULL(expr, (int){0},"\"\\n\"");
                        else if (ch=='\t') SNPRINTF_FULL(expr, (int){0},"\"\\t\"");
                        else if (ch=='\r') SNPRINTF_FULL(expr, (int){0},"\"\\r\"");
                        else if (ch=='\\') SNPRINTF_FULL(expr, (int){0},"\"\\\\\"");
                        else if (ch=='\"') SNPRINTF_FULL(expr, (int){0},"\"\\\"\"");
                        else SNPRINTF_FULL(expr, (int){0},"\"%c\"", ch);
                    } else if (arg.type == TOKEN_INT_LIT) {
                        int iv = (int)atoi(arg.value);
                        if (iv=='\n') SNPRINTF_FULL(expr, (int){0},"\"\\n\"");
                        else if (iv=='\t') SNPRINTF_FULL(expr, (int){0},"\"\\t\"");
                        else if (iv=='\r') SNPRINTF_FULL(expr, (int){0},"\"\\r\"");
                        else if (iv=='\\') SNPRINTF_FULL(expr, (int){0},"\"\\\\\"");
                        else if (iv=='\"') SNPRINTF_FULL(expr, (int){0},"\"\\\"\"");
                        else if (iv>=32 && iv<=126) SNPRINTF_FULL(expr, (int){0},"\"%c\"", (char)iv);
                        else SNPRINTF_FULL(expr, (int){0}, "({ char *_tc=_ltng_ds_new(\"\"); int _cv=%d; if(_cv=='\\n') _ltng_ds_set(&_tc,\"\\n\"); else if(_cv=='\\t') _ltng_ds_set(&_tc,\"\\t\"); else if(_cv=='\\r') _ltng_ds_set(&_tc,\"\\r\"); else if(_cv=='\\\\') _ltng_ds_set(&_tc,\"\\\\\"); else if(_cv=='\\\"') _ltng_ds_set(&_tc,\"\\\"\"); else _ltng_ds_setfmt(&_tc,\"%%c\",(char)_cv); char *_r=_ltng_as(_tc); free(_tc); _r; })", iv);
                    } else if (arg.type == TOKEN_CHAR) {
                        /* token value for char literal is the char content (possibly escaped like n or \\) */
                        if (arg.value[0]=='\\' && arg.value[1]) SNPRINTF_FULL(expr, (int){0},"\"\\%c\"", arg.value[1]);
                        else if (arg.value[0]=='\n') SNPRINTF_FULL(expr, (int){0},"\"\\n\"");
                        else if (arg.value[0]=='\t') SNPRINTF_FULL(expr, (int){0},"\"\\t\"");
                        else if (arg.value[0]=='\r') SNPRINTF_FULL(expr, (int){0},"\"\\r\"");
                        else if (arg.value[0]=='\\') SNPRINTF_FULL(expr, (int){0},"\"\\\\\"");
                        else if (arg.value[0]=='\"') SNPRINTF_FULL(expr, (int){0},"\"\\\"\"");
                        else SNPRINTF_FULL(expr, (int){0},"\"%c\"", arg.value[0]?arg.value[0]:'\0');
                    } else { char *m = mangle_name_alloc(arg.value); if(symbol_table_has(table,m)) { const char *cn=symbol_table_get_cname(table,m); SNPRINTF_FULL(expr, (int){0},"(_ltng_is_num_str(%s)?((char[]){(char)atoll(%s),0}):((char[]){(%s)[0]? (%s)[0]:0,0}))",cn,cn,cn,cn);} else SNPRINTF_FULL(expr, (int){0},"\"\""); }
                }
            }
            }
            if (!handled) {
                /* Complex/runtime arg: compile conversion expression via general path, then adapt for typed storage */
                char *conv_expr_src = (char*)malloc(256); if(conv_expr_src) conv_expr_src[0]=0;
                SNPRINTF_FULL(conv_expr_src, (int){0}, "%s(%s)", conv.value, inner_raw);
                int compiled_cap = 256;
                char *compiled = (char*)malloc(compiled_cap); if(compiled) compiled[0]=0; compiled[0] = '\0';
                VarType ctype = parse_expression_from_string(conv_expr_src, table, &compiled, &compiled_cap);
                if (compiled[0] == '\0') SNPRINTF_FULL(compiled, (int){0}, "0");
                if (strcmp(conv.value, "toint") == 0 || strcmp(conv.value, "int") == 0) {
                    expr_type = TYPE_INT;
                    if (ctype == TYPE_INT || ctype == TYPE_BOOL) SNPRINTF_FULL(expr, (int){0},"(long long)(%s)", compiled);
                    else SNPRINTF_FULL(expr, (int){0},"(long long)atoll(%s)", compiled);
                } else if (strcmp(conv.value, "tofloat") == 0 || strcmp(conv.value, "float") == 0) {
                    expr_type = TYPE_FLOAT;
                    if (ctype == TYPE_FLOAT || ctype == TYPE_NUM) SNPRINTF_FULL(expr, (int){0},"(double)(%s)", compiled);
                    else if (ctype == TYPE_INT || ctype == TYPE_BOOL) SNPRINTF_FULL(expr, (int){0},"(double)(%s)", compiled);
                    else SNPRINTF_FULL(expr, (int){0},"(double)atof(%s)", compiled);
                } else if (strcmp(conv.value, "tonum") == 0 || strcmp(conv.value, "num") == 0) {
                    expr_type = TYPE_NUM;
                    if (ctype == TYPE_FLOAT || ctype == TYPE_NUM) SNPRINTF_FULL(expr, (int){0},"(double)(%s)", compiled);
                    else if (ctype == TYPE_INT || ctype == TYPE_BOOL) SNPRINTF_FULL(expr, (int){0},"(double)(%s)", compiled);
                    else SNPRINTF_FULL(expr, (int){0},"(double)atof(%s)", compiled);
                } else if (strcmp(conv.value, "tobool") == 0 || strcmp(conv.value, "bool") == 0) {
                    expr_type = TYPE_BOOL;
                    if (ctype == TYPE_BOOL) SNPRINTF_FULL(expr, (int){0},"%s", compiled);
                    else SNPRINTF_FULL(expr, (int){0},"(((%s)[0]!='\\0'&&strcmp(%s,\"0\")!=0&&strcmp(%s,\"false\")!=0&&strcmp(%s,\"f\")!=0)?\"true\":\"false\")", compiled, compiled, compiled, compiled);
                } else if (strcmp(conv.value, "tochar") == 0 || strcmp(conv.value, "char") == 0) {
                    expr_type = TYPE_CHAR;
                    SNPRINTF_FULL(expr, (int){0},"%s", compiled);
                } else {
                    expr_type = TYPE_STRING;
                    SNPRINTF_FULL(expr, (int){0},"%s", compiled);
                }
            }
            VarType _let_vt = expr_type;
            if (strcmp(conv.value,"tobool")==0||strcmp(conv.value,"bool")==0) _let_vt = TYPE_BOOL;
            if (strcmp(conv.value,"tochar")==0||strcmp(conv.value,"char")==0) _let_vt = TYPE_CHAR;
            symbol_table_add(table, mangled, _let_vt);
            const char *cname = symbol_table_get_cname(table, mangled);
            ASTNode *node = create_node(NODE_LET, cname, expr);
            node->var_type = _let_vt;
            if (node->var_type == TYPE_INT || node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM) node->is_expr = 1;
            else if (node->var_type == TYPE_BOOL) {
                node->is_expr = 0; /* "true"/"false" literal strings stored as bool value */
                /* if complex expr produced C ternary string expr, treat as expr copy */
                if (strchr(expr, '(') != NULL || strncmp(expr, "_ltng", 5) == 0) node->is_expr = 1;
            } else {
                /* string/char */
                node->is_expr = 1;
                if (expr[0] == '"' && strchr(expr, '(') == NULL) node->is_expr = 1; /* string literal copied via snprintf in some paths */
            }
            emit(node);
            return;
        }
        Token _st = lexer_peek(lexer);
        char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
        VarType expr_type = collect_expression(lexer, table, &expr, &expr_cap256, 0, 0, NULL, NULL, NULL, NULL);
        Token _etok = lexer_peek(lexer);
        symbol_table_add(table, mangled, expr_type);
        const char *cname = symbol_table_get_cname(table, mangled);
        if (expr_type == TYPE_ARRAY) {
            symbol_table_set_array_dims(table, mangled, 1, (int[]){0});
            symbol_table_set_array_elem_type(table, mangled, TYPE_NULL);
            ASTNode *node = create_node(NODE_LET, cname, expr);
            node->var_type = TYPE_ARRAY;
            node->is_expr = 1;
            node->array_elem_count = 0;
            node->array_dim_count = 1;
            node->array_dims = malloc(sizeof(int)); if(node->array_dims) node->array_dims[0] = 0;
            { char *_sx=ltng_src_slice(lexer->source,_st.line,_st.col,_etok.line,_etok.col); if(_sx){ node->src_expr=_sx; } }
            emit(node);
            return;
        }
        ASTNode *node = create_node(NODE_LET, cname, expr);
        node->var_type = expr_type;
        node->is_expr = 1;
        { char *_sx=ltng_src_slice(lexer->source,_st.line,_st.col,_etok.line,_etok.col); if(_sx){ node->src_expr=_sx; } }
        emit(node);
        return;
    } else {
        Token peek_first = lexer_peek(lexer);
        int use_expr = has_operator_ahead(lexer) || peek_first.type == TOKEN_LPAREN ||
            peek_first.type == TOKEN_MINUS || peek_first.type == TOKEN_BANG;
        if (!use_expr && peek_first.type == TOKEN_IDENT &&
            !is_bool_value(peek_first.value) && !is_type_keyword(peek_first.value)) {
            int saved = lexer->current;
            lexer_next(lexer);
            Token peek_second = lexer_peek(lexer);
            lexer->current = saved;
            if (peek_second.type == TOKEN_NEWLINE || peek_second.type == TOKEN_EOF || peek_second.type == TOKEN_LPAREN || peek_second.type == TOKEN_DOT) {
                use_expr = 1;
            }
        }
        if (use_expr) {
            char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
            /* Skip try_parse_sole_call_expr for array.push/pop - let
               collect_expression handle them as inline C expressions */
            if (!(lexer->current + 2 < lexer->count &&
                  lexer->tokens[lexer->current + 1].type == TOKEN_DOT &&
                  lexer->tokens[lexer->current + 2].type == TOKEN_IDENT &&
                  (strcmp(lexer->tokens[lexer->current + 2].value, "push") == 0 ||
                   strcmp(lexer->tokens[lexer->current + 2].value, "pop") == 0))) {
                VarType call_type = TYPE_STRING;
                char *call_cname = NULL;
                if (try_parse_sole_call_expr(lexer, table, &expr, &expr_cap256, 1, &call_type, &call_cname)) {
                    VarType store_type = (call_type == TYPE_VOID) ? TYPE_STRING : call_type;
                    ObjSchema *ret_sc = NULL;
                    if (store_type == TYPE_OBJECT && call_cname[0]) {
                        FuncInfo *cfi = find_funcinfo_by_cname(call_cname);
                        if (!cfi) {
                            for (int i = 0; i < g_func_count; i++) {
                                if (strcmp(g_funcs[i].src, call_cname) == 0 || strcmp(g_funcs[i].name, call_cname) == 0) { cfi = &g_funcs[i]; break; }
                            }
                        }
                        if (cfi && cfi->return_obj_base[0]) ret_sc = obj_lookup(cfi->return_obj_base);
                        if (!ret_sc) {
                            ASTNode *cfn = find_function_node_by_cname(call_cname);
                            if (cfn && cfn->return_obj_base[0]) ret_sc = obj_lookup(cfn->return_obj_base);
                        }
                    }
                    if (ret_sc) {
                        const char *cname = symbol_table_get_cname(table, mangled);
                        symbol_table_add(table, mangled, TYPE_OBJECT);
                        ObjSchema ds; objschema_deep_copy(&ds, ret_sc);
                        free(ds.var); ds.var = ltng_strdup(cname);
                        obj_build_all(&ds);
                        obj_register(cname, &ds);
                        objschema_free(&ds);
                        ASTNode *node = create_node(NODE_LET, cname, expr);
                        node->var_type = TYPE_OBJECT;
                        node->is_expr = 1;
                        node->is_default = 1;
                        emit(node);
                        /* copy returned object fields from function staging area */
                        for (int i = 0; i < ret_sc->count; i++) {
                            char *df = obj_resolve_field_alloc(cname, ret_sc->fields[i].name);
                            char *stage_base = _ltng_cfmt("__ltng_oret_%s", call_cname);
                            char *sf = obj_resolve_field_alloc(stage_base, ret_sc->fields[i].name);
                            ASTNode *sn = create_node(NODE_SET, df ? df : "", sf ? sf : "");
                            sn->var_type = TYPE_STRING;
                            sn->is_expr = 1;
                            sn->is_variable = 1;
                            emit(sn);
                            free(df); free(stage_base); free(sf);
                        }
                        return;
                    }
                    /* num dtype rule: mutable unlocked let declared with int/float value becomes num */
                    if (!dtype_decl && (store_type == TYPE_INT || store_type == TYPE_FLOAT)) {
                        store_type = TYPE_NUM;
                    }
                    symbol_table_add(table, mangled, store_type);
                    const char *cname = symbol_table_get_cname(table, mangled);
                    if (store_type == TYPE_ARRAY) {
                        symbol_table_set_array_dims(table, mangled, 1, (int[]){0});
                        VarType _ret_et = TYPE_NULL; int _ret_allowed = 0;
                        int _has_ret_et = (call_cname && infer_function_array_elem_type(call_cname, &_ret_et, &_ret_allowed));
                        if (g_last_passthrough_array_elem_type != TYPE_NULL || g_last_passthrough_array_allowed != 0) {
                            _ret_et = g_last_passthrough_array_elem_type;
                            _ret_allowed = g_last_passthrough_array_allowed;
                            _has_ret_et = 1;
                        }
                        if (_has_ret_et) {
                            symbol_table_set_array_elem_type(table, mangled, _ret_et);
                            if (_ret_allowed) symbol_table_set_array_allowed_types(table, mangled, _ret_allowed);
                        } else {
                            symbol_table_set_array_elem_type(table, mangled, TYPE_NULL);
                        }
                        ASTNode *node = create_node(NODE_LET, cname, expr);
                        node->var_type = TYPE_ARRAY;
                        node->is_expr = 1;
                        node->is_default = 1;
                        node->array_elem_count = 0;
                        node->array_dim_count = 1;
                        node->array_dims = malloc(sizeof(int)); if(node->array_dims) node->array_dims[0]=0;
                        emit(node);
                        return;
                    }
                    ASTNode *node = create_node(NODE_LET, cname, expr);
                    node->var_type = store_type;
                    node->is_expr = 1;
                    node->is_default = 1; /* sole call result */
                    emit(node);
                    return;
                }
            }
            int expr_cap256_1 = 256; VarType expr_type = collect_expression(lexer, table, &expr, &expr_cap256_1, 0, 0, NULL, NULL, NULL, NULL);
            /* num dtype rule: mutable unlocked let declared with int/float value becomes num */
            if (!dtype_decl && (expr_type == TYPE_INT || expr_type == TYPE_FLOAT)) {
                expr_type = TYPE_NUM;
            }
            symbol_table_add(table, mangled, expr_type);
            const char *cname = symbol_table_get_cname(table, mangled);
            if (expr_type == TYPE_ARRAY) {
                symbol_table_set_array_dims(table, mangled, 1, (int[]){0});
                symbol_table_set_array_elem_type(table, mangled, TYPE_NULL);
                ASTNode *node = create_node(NODE_LET, cname, expr);
                node->var_type = TYPE_ARRAY;
                node->is_expr = 1;
                node->array_elem_count = 0;
                node->array_dim_count = 1;
                node->array_dims = malloc(sizeof(int)); if(node->array_dims) node->array_dims[0] = 0;
                emit(node);
                return;
            }
            ASTNode *node = create_node(NODE_LET, cname, expr);
            node->var_type = expr_type;
            node->is_expr = 1;
            emit(node);
            return;
        }
        Token typeof_val = {0};
        if (try_parse_typeof(lexer, table, &typeof_val)) {
            if (typeof_val.type == TOKEN_STRING && typeof_val.value && strncmp(typeof_val.value, "\1RT:", 4) == 0) {
                if (dtype_decl) { symbol_table_add_locked(table, mangled, TYPE_STRING); } else { symbol_table_add(table, mangled, TYPE_STRING); }
                const char *_tcname = symbol_table_get_cname(table, mangled);
                ASTNode *_tn = create_node(NODE_LET, _tcname, typeof_val.value + 4);
                _tn->var_type = TYPE_STRING; _tn->is_expr = 1; emit(_tn); return;
            }
            value = typeof_val;
        } else {
            Token peek_check = lexer_peek(lexer);
            if (peek_check.type == TOKEN_IDENT && strcmp(peek_check.value, "typeof") == 0) {
                skip_to_newline(lexer);
                return;
            }
            value = lexer_next(lexer);
            if (value.type != TOKEN_STRING && value.type != TOKEN_INT_LIT &&
                value.type != TOKEN_FLOAT_LIT && value.type != TOKEN_CHAR &&
                !(value.type == TOKEN_IDENT && is_bool_value(value.value))) {
                error_state_add(parser_errors, value.line, value.col,
                    "Expected value after '='");
                skip_to_newline(lexer);
                return;
            }
        }
        if (value.type == TOKEN_CHAR) {
            vtype = TYPE_STRING;
        } else if (value.type == TOKEN_STRING) {
            vtype = TYPE_STRING;
        } else {
            vtype = detect_type(value.value);
        }
    }

    /* num dtype rule: mutable unlocked let declared with int/float value becomes num */
    if (!dtype_decl && (vtype == TYPE_INT || vtype == TYPE_FLOAT)) {
        vtype = TYPE_NUM;
    }

    if (dtype_decl) {
        symbol_table_add_locked(table, mangled, vtype);
    } else {
        symbol_table_add(table, mangled, vtype);
    }
    const char *cname = symbol_table_get_cname(table, mangled);

    resolve_string_interpolation(&value, table, value.line, value.col);

    ASTNode *node = create_node(NODE_LET, cname, value.value);
    node->var_type = vtype;
    if (dtype_decl) node->is_type_decl = 1;

    emit(node);
}

void parse_const(Lexer *lexer, SymbolTable *table) {
    Token const_tok = lexer_next(lexer);

    /* Phase 2: declarations are allowed in control-flow and nested blocks */

    Token name = lexer_next(lexer);
    if (!token_is_name(name)) {
        error_state_add(parser_errors, const_tok.line, const_tok.col + 6,
            "Expected variable name after 'const'");
        skip_to_newline(lexer);
        return;
    }

    if (is_ltng_reserved(name.value)) {
        error_state_add(parser_errors, name.line, name.col,
            "Cannot use reserved word as variable name");
        skip_to_newline(lexer);
        return;
    }

    char *mangled = mangle_name_alloc(name.value);
    SymbolTable *root = table;
    while (root->parent) root = root->parent;

    if (table->parent != NULL && ltng_global_let_name_exists(mangled)) {
        error_state_add(parser_errors, name.line, name.col,
            "Cannot redeclare global variable in local scope");
        skip_to_newline(lexer);
        return;
    }
    if (ltng_decl_name_exists(mangled) || symbol_table_has(table, mangled) || symbol_table_has(root, mangled)) {
        error_state_add(parser_errors, name.line, name.col,
            "Variable already declared in this scope");
        skip_to_newline(lexer);
        return;
    }
    ltng_register_decl_name(mangled);

    Token equals = lexer_next(lexer);
    if (equals.type != TOKEN_EQUALS) {
        error_state_add(parser_errors, name.line, name.col,
            "Expected '=' after variable name");
        skip_to_newline(lexer);
        return;
    }

    /* anonymous function expression: const f = function(params) { ... } */
    if (lexer_peek(lexer).type == TOKEN_FUNCTION) {
        Token after_fn = lexer->tokens[lexer->current + 1];
        if (after_fn.type == TOKEN_LPAREN) {
            ASTNode *fn = parse_function(lexer, table, g_enclosing_cname);
            if (fn && g_program_ref) {
                fn->next = g_program_ref->functions;
                g_program_ref->functions = fn;
            }
            symbol_table_add_locked(root, mangled, TYPE_STRING);
            symbol_table_set_func_ref(root, mangled, fn ? fn->name : "", -1);
            if (fn) {
                int pc = 0;
                for (ASTNode *p = fn->params; p; p = p->next) pc++;
                symbol_table_set_func_ref(root, mangled, fn->name, pc);
            }
            const char *cname = symbol_table_get_cname(root, mangled);
            char *fval = (char*)malloc(256); if(fval) fval[0]=0;
            if (fn && fn->capture_count > 0) {
                char *expr = (char*)malloc(256); if(expr) expr[0]=0;
                SNPRINTF_FULL(expr, (int){0}, "\"%s\"", fn->name);
                for (int ci = 0; ci < fn->capture_count; ci++) {
                    char *tmp = (char*)malloc(256); if(tmp) tmp[0]=0;
                    SNPRINTF_FULL(tmp, (int){0}, "_ltng_add_sn(_ltng_add_sn(%s,\"\\001\"),_ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s)))", expr, fn->captures[ci]);
                    SNPRINTF_FULL(expr, (int){0}, "%s", tmp);
                }
                SNPRINTF_FULL(fval, (int){0}, "%s", expr);
            } else {
                SNPRINTF_FULL(fval, (int){0}, "\"%s\"", fn ? fn->name : "");
            }
            ASTNode *node = create_node(NODE_CONST, cname, fval);
            node->var_type = TYPE_STRING;
            node->is_expr = 1;
            emit(node);
            return;
        }
    }

    /* named function reference: const f = someFunc */
    if (lexer_peek(lexer).type == TOKEN_IDENT) {
        Token fnref_tok = lexer_peek(lexer);
        Token after_fnref = (lexer->current + 1 < lexer->count) ? lexer->tokens[lexer->current + 1] : fnref_tok;
        if (after_fnref.type == TOKEN_NEWLINE || after_fnref.type == TOKEN_EOF ||
            after_fnref.type == TOKEN_RBRACE) {
            char *mangled_ref = mangle_name_alloc(fnref_tok.value);
            int is_var = symbol_table_has(table, mangled_ref) || symbol_table_has(table, fnref_tok.value);
            char *ref_cname = NULL; int ref_pc = -1;
            if (!is_var && resolve_func_ref_info(table, fnref_tok.value, &ref_cname, &ref_pc)) {
                lexer_next(lexer);
                symbol_table_add_locked(root, mangled, TYPE_STRING);
                symbol_table_set_func_ref(root, mangled, ref_cname, ref_pc);
                const char *cname = symbol_table_get_cname(root, mangled);
                ASTNode *_rfn = find_function_ast_by_name(ref_cname);
                char *fval = (char*)malloc(256); if(fval) fval[0]=0;
                if (_rfn && _rfn->capture_count > 0) {
                    SNPRINTF_FULL(fval, (int){0}, "\"%s\"", ref_cname);
                    for (int _ci = 0; _ci < _rfn->capture_count; _ci++) {
                        char *_old = fval;
                        fval = _ltng_cfmt("_ltng_add_sn(_ltng_add_sn(%s,\"\\001\"),_ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s)))", _old ? _old : "\"\"", _rfn->captures[_ci]);
                        free(_old);
                    }
                } else {
                    SNPRINTF_FULL(fval, (int){0}, "\"%s\"", ref_cname);
                }
                ASTNode *node = create_node(NODE_CONST, cname, fval);
                node->var_type = TYPE_STRING;
                node->is_expr = 1;
                emit(node);
                return;
            }
        }
    }

    /* object literal */
    if (lexer_peek(lexer).type == TOKEN_LBRACE) {
        lexer_next(lexer); /* consume { */
        parse_object_literal(lexer, table, mangled, 1, 0);
        return;
    }

    /* array literal: const x = [1,2,3] or [[1,2],[3,4]] */
    if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
        int _al_saved = lexer->current;
        lexer_next(lexer); /* consume [ */
        ASTNode *arr = create_node(NODE_ARRAY_LIT, mangled, "");
        if (!parse_array_literal(lexer, table, arr)) {
            error_state_add(parser_errors, const_tok.line, const_tok.col,
                "Invalid array literal");
            skip_to_newline(lexer);
            return;
        }
        Token _al_next = lexer_peek(lexer);
        if (_al_next.type == TOKEN_DOT || _al_next.type == TOKEN_LBRACKET) {
            free_node_list(arr);
            lexer->current = _al_saved;
            char *_expr = (char*)malloc(256); int _expr_cap256 = 256; if(_expr) _expr[0]=0;
            VarType _etype = collect_expression(lexer, table, &_expr, &_expr_cap256, 0, 0, NULL,NULL,NULL,NULL);
            symbol_table_add_locked(root, mangled, _etype);
            symbol_table_set_const(root, mangled, 1);
            const char *_cac = symbol_table_get_cname(root, mangled);
            ASTNode *node = create_node(NODE_CONST, _cac, _expr);
            node->var_type = _etype;
            node->is_expr = 1;
            if (_etype == TYPE_ARRAY) node->array_elem_count = 0;
            emit(node);
            return;
        }
        symbol_table_add_locked(root, mangled, TYPE_ARRAY);
        symbol_table_set_array_dims(table, mangled, arr->array_dim_count, arr->array_dims);
        symbol_table_set_array_elem_type(root, mangled, arr->array_elem_type); symbol_table_set_array_allowed_types(table, mangled, arr->array_allowed_types);
        symbol_table_set_const(root, mangled, 1);
        const char *_cac = symbol_table_get_cname(root, mangled);
        ASTNode *node = create_node(NODE_CONST, _cac, arr->value);
        node->var_type = TYPE_ARRAY;
        node->array_dim_count = arr->array_dim_count;
        node->array_dims = malloc(arr->array_dim_count * sizeof(int));
        for (int d = 0; d < arr->array_dim_count; d++) {
            node->array_dims[d] = arr->array_dims[d];
        }
        node->array_elem_count = arr->array_elem_count;
        node->array_elem_type = arr->array_elem_type; node->array_allowed_types = arr->array_allowed_types;
        node->is_expr = 0;
        emit(node);
        free_node_list(arr);
        return;
    }

    /* const b = a        (array copy/alias)
       const b = a.copy() (array copy via method)
       const b = a.slice(s, e) (array slice via method) */
    {
        Token src_tok = lexer_peek(lexer);
        if (src_tok.type == TOKEN_IDENT && !is_type_keyword(src_tok.value) && !is_bool_value(src_tok.value)) {
            char *sm = mangle_name_alloc(src_tok.value);
            if (symbol_table_has(table, sm) && symbol_table_get(table, sm) == TYPE_ARRAY) {
                Token n2 = lexer->tokens[lexer->current + 1];
                if (n2.type == TOKEN_NEWLINE || n2.type == TOKEN_EOF || n2.type == TOKEN_RBRACE) {
                    /* const b = a - plain alias/copy */
                    lexer_next(lexer); /* consume src ident */
                    const char *scname = symbol_table_get_cname(table, sm);
                    int *src_dims = NULL; int src_dim_count = 0;
                    if (symbol_table_get_array_dims(table, sm, &src_dims, &src_dim_count))
                        symbol_table_set_array_dims(table, mangled, src_dim_count, src_dims);
                    symbol_table_add_locked(root, mangled, TYPE_ARRAY);
                    symbol_table_set_const(root, mangled, 1);
                    if (src_dim_count > 0) symbol_table_set_array_dims(table, mangled, src_dim_count, src_dims);
                    symbol_table_set_array_elem_type(root, mangled, symbol_table_get_array_elem_type(table, sm));
                    const char *dcname = symbol_table_get_cname(root, mangled);
                    ASTNode *cp = create_node(NODE_ARRAY_COPY, dcname, (char *)scname);
                    cp->is_expr = 1; cp->is_alias = 1; cp->array_elem_count = -1;
                    cp->var_type = TYPE_ARRAY;
                    emit(cp);
                    return;
                } else if (n2.type == TOKEN_DOT) {
                    Token n3 = lexer->tokens[lexer->current + 2];
                    if ((n3.type == TOKEN_IDENT || token_is_name(n3)) &&
                        strcmp(n3.value, "copy") == 0) {
                        /* const b = a.copy() */
                        lexer_next(lexer); /* consume src ident */
                        lexer_next(lexer); /* consume . */
                        lexer_next(lexer); /* consume copy */
                        if (lexer_peek(lexer).type != TOKEN_LPAREN) {
                            error_state_add(parser_errors, n3.line, n3.col, "Expected '(' after 'copy'");
                            skip_to_newline(lexer); return;
                        }
                        lexer_next(lexer); /* consume ( */
                        if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                            error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after 'copy()'");
                            skip_to_newline(lexer); return;
                        }
                        lexer_next(lexer); /* consume ) */
                        const char *scname = symbol_table_get_cname(table, sm);
                        int *src_dims2 = NULL; int src_dim_count2 = 0;
                        if (symbol_table_get_array_dims(table, sm, &src_dims2, &src_dim_count2))
                            symbol_table_set_array_dims(table, mangled, src_dim_count2, src_dims2);
                        symbol_table_add_locked(root, mangled, TYPE_ARRAY);
                        symbol_table_set_const(root, mangled, 1);
                        if (src_dim_count2 > 0) symbol_table_set_array_dims(table, mangled, src_dim_count2, src_dims2);
                        symbol_table_set_array_elem_type(root, mangled, symbol_table_get_array_elem_type(table, sm));
                        const char *dcname = symbol_table_get_cname(root, mangled);
                        ASTNode *node = create_node(NODE_CONST, dcname, "");
                        node->var_type = TYPE_ARRAY;
                        node->array_elem_type = symbol_table_get_array_elem_type(table, sm); node->array_allowed_types = symbol_table_get_array_allowed_types(table, sm);
                        node->is_expr = 0;
                        emit(node);
                        ASTNode *cp = create_node(NODE_ARRAY_COPY, dcname, (char *)scname);
                        cp->is_expr = 1;
                        emit(cp);
                        /* Support chaining: const b = a.copy().sort().reverse() */
                        emit_chained_methods_on_array_var(lexer, table, name.value, mangled);
                        return;
                    } else if ((n3.type == TOKEN_IDENT || token_is_name(n3)) &&
                               strcmp(n3.value, "slice") == 0) {
                        /* const b = a.slice(s, e) */
                        lexer_next(lexer); /* consume src ident */
                        lexer_next(lexer); /* consume . */
                        lexer_next(lexer); /* consume slice */
                        if (lexer_peek(lexer).type != TOKEN_LPAREN) {
                            error_state_add(parser_errors, n3.line, n3.col, "Expected '(' after 'slice'");
                            skip_to_newline(lexer); return;
                        }
                        lexer_next(lexer); /* consume ( */
                        char *start_expr = (char*)malloc(256); int start_expr_cap256 = 256; if(start_expr) start_expr[0]=0;
                        collect_expression(lexer, table, &start_expr, &start_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                        if (lexer_peek(lexer).type != TOKEN_COMMA) {
                            error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ',' after slice start");
                            skip_to_newline(lexer); return;
                        }
                        lexer_next(lexer); /* consume , */
                        char *end_expr = (char*)malloc(256); int end_expr_cap256 = 256; if(end_expr) end_expr[0]=0;
                        collect_expression(lexer, table, &end_expr, &end_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                        if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                            error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' after slice end");
                            skip_to_newline(lexer); return;
                        }
                        lexer_next(lexer); /* consume ) */
                        const char *scname = symbol_table_get_cname(table, sm);
                        symbol_table_add_locked(root, mangled, TYPE_ARRAY);
                        symbol_table_set_const(root, mangled, 1);
                        symbol_table_set_array_elem_type(root, mangled, symbol_table_get_array_elem_type(table, sm));
                        const char *dcname = symbol_table_get_cname(root, mangled);
                        ASTNode *node = create_node(NODE_CONST, dcname, "");
                        node->var_type = TYPE_ARRAY;
                        node->array_elem_type = symbol_table_get_array_elem_type(table, sm); node->array_allowed_types = symbol_table_get_array_allowed_types(table, sm);
                        node->is_expr = 0;
                        emit(node);
                        char *slrange = (char*)malloc(256); if(slrange) slrange[0]=0;
                        SNPRINTF_FULL(slrange, (int){0}, "%s,%s", start_expr, end_expr);
                        ASTNode *sl = create_node(NODE_ARRAY_SLICE, dcname, (char *)scname);
                        { free(sl->array_index); sl->array_index = ltng_strdup(slrange); }
                        sl->is_expr = 1;
                        emit(sl);
                        /* Support chaining: const b = a.slice(1,3).sort() */
                        emit_chained_methods_on_array_var(lexer, table, name.value, mangled);
                        return;
                    }
                }
            }
        }
    }

    /* const x = make().copy()/slice(...) where make() returns TYPE_ARRAY. */
    {
        Token _ac = lexer_peek(lexer);
        if ((_ac.type == TOKEN_IDENT || token_is_name(_ac)) && is_callable_ident(table, _ac.value) &&
            lexer->current + 1 < lexer->count && lexer->tokens[lexer->current + 1].type == TOKEN_LPAREN) {
            char *_ac_fm = NULL;
            if (!is_function_name_scoped(table, _ac.value) &&
                symbol_table_get_func_ref(table, _ac.value, &_ac_fm, &(int){0})) {
            } else {
                char *_rn = resolve_func_name(table, _ac.value);
                _ac_fm = _rn ? _rn : mangle_name_alloc(_ac.value);
            }
            VarType _ac_rt = infer_function_return_type(_ac_fm ? _ac_fm : "");
            if (_ac_rt == TYPE_ARRAY) {
                int _ac_saved = lexer->current;
                lexer_next(lexer); lexer_next(lexer);
                ASTNode *_ac_call = parse_call_node(lexer, table, _ac.value, _ac.line, _ac.col, NULL);
                char *_ac_cexpr = (char*)malloc(256); int _ac_cexpr_cap256 = 256; if(_ac_cexpr) _ac_cexpr[0]=0;
                build_call_cexpr(_ac_call, &_ac_cexpr, &_ac_cexpr_cap256, table);
                Token _ac_dot = lexer_peek(lexer);
                if (_ac_dot.type == TOKEN_DOT) {
                    int _ac_sd = lexer->current;
                    lexer_next(lexer);
                    Token _ac_mn = lexer_next(lexer);
                    if ((token_is_name(_ac_mn)) && (strcmp(_ac_mn.value,"copy")==0 || strcmp(_ac_mn.value,"slice")==0) &&
                        lexer_peek(lexer).type == TOKEN_LPAREN) {
                        lexer_next(lexer);
                        char *_ac_se=NULL,*_ac_ee=NULL;
                        if (strcmp(_ac_mn.value,"slice")==0) {
                            _ac_se=(char*)malloc(256); int _ac_se_cap256 = 256; if(_ac_se)_ac_se[0]=0;
                            collect_expression(lexer,table,&_ac_se,&_ac_se_cap256,1,1,NULL,NULL,NULL,NULL);
                            if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                            _ac_ee=(char*)malloc(256); int _ac_ee_cap256 = 256; if(_ac_ee)_ac_ee[0]=0;
                            collect_expression(lexer,table,&_ac_ee,&_ac_ee_cap256,1,0,NULL,NULL,NULL,NULL);
                        }
                        if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                        Token _ac_end = lexer_peek(lexer);
                        if (_ac_end.type == TOKEN_NEWLINE || _ac_end.type == TOKEN_EOF || _ac_end.type == TOKEN_RBRACE) {
                            static int _ac_id=0; _ac_id++;
                            char *_ac_tmpn = _ltng_cfmt("__ac_const%d", _ac_id);
                            char *_ac_tmpm = mangle_name_alloc(_ac_tmpn); free(_ac_tmpn);
                            symbol_table_add(table, _ac_tmpm, TYPE_ARRAY);
                            VarType _ac_et = TYPE_NULL; int _ac_et_allowed = 0;
                            if (infer_function_array_elem_type(_ac_fm, &_ac_et, &_ac_et_allowed))
                                symbol_table_set_array_elem_type(table, _ac_tmpm, _ac_et);
                            else
                                symbol_table_set_array_elem_type(table, _ac_tmpm, TYPE_NULL);
                            if (_ac_et_allowed) symbol_table_set_array_allowed_types(table, _ac_tmpm, _ac_et_allowed);
                            const char *_ac_tc = symbol_table_get_cname(table, _ac_tmpm);
                            ASTNode *_ac_let = create_node(NODE_LET, _ac_tc, _ac_cexpr);
                            _ac_let->var_type = TYPE_ARRAY; _ac_let->is_expr = 1; _ac_let->array_elem_count = 0;
                            emit(_ac_let);
                            symbol_table_add_locked(root, mangled, TYPE_ARRAY);
                            symbol_table_set_const(root, mangled, 1);
                            symbol_table_set_array_elem_type(root, mangled, _ac_et);
                            if (_ac_et_allowed) symbol_table_set_array_allowed_types(root, mangled, _ac_et_allowed);
                            const char *_ac_dc = symbol_table_get_cname(root, mangled);
                            ASTNode *_ac_dlet = create_node(NODE_CONST, _ac_dc, "");
                            _ac_dlet->var_type = TYPE_ARRAY; _ac_dlet->array_elem_type = _ac_et; _ac_dlet->is_expr = 0;
                            emit(_ac_dlet);
                            ASTNode *_ac_cp = create_node(strcmp(_ac_mn.value,"copy")==0?NODE_ARRAY_COPY:NODE_ARRAY_SLICE, _ac_dc, (char*)_ac_tc);
                            if (strcmp(_ac_mn.value,"slice")==0) { char *_idx2=_ltng_cfmt("%s,%s",_ac_se?_ac_se:"0",_ac_ee?_ac_ee:"0"); free(_ac_cp->array_index); _ac_cp->array_index=_idx2?_idx2:ltng_strdup("0,0"); }
                            _ac_cp->var_type=TYPE_ARRAY; _ac_cp->array_elem_type=_ac_et; _ac_cp->is_expr=1;
                            emit(_ac_cp);
                            free(_ac_se); free(_ac_ee); free(_ac_cexpr); free(_ac_fm);
                            return;
                        }
                        free(_ac_se); free(_ac_ee);
                    }
                    lexer->current = _ac_sd;
                }
                free(_ac_cexpr);
                lexer->current = _ac_saved;
            }
            free(_ac_fm);
        }
    }

    Token next = lexer_peek(lexer);
    VarType vtype;
    Token value;

    int is_type_conv_call = (next.type == TOKEN_IDENT && is_type_conversion(next.value) &&
                             lexer->current + 1 < lexer->count &&
                             lexer->tokens[lexer->current + 1].type == TOKEN_LPAREN);

    /* const requires a value assignment: const x = <value>
       Type-only declarations like 'const x = int' are not supported. */
    if (next.type == TOKEN_IDENT && is_type_keyword(next.value) && !is_type_conv_call) {
        error_state_add(parser_errors, next.line, next.col,
            "const requires a value assignment, not a type declaration");
        skip_to_newline(lexer);
        return;
    } else if (is_type_conv_call) {
        /* Type conversion call: const x = int("3.14") */
        Token _st = lexer_peek(lexer);
        char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
        VarType expr_type = collect_expression(lexer, table, &expr, &expr_cap256, 0, 0, NULL, NULL, NULL, NULL);
        Token _etok = lexer_peek(lexer);
        symbol_table_add_locked(root, mangled, expr_type);
        symbol_table_set_const(root, mangled, 1);
        ASTNode *node = create_node(NODE_CONST, mangled, expr);
        node->var_type = expr_type;
        node->is_expr = 1;
        { char *_sx=ltng_src_slice(lexer->source,_st.line,_st.col,_etok.line,_etok.col); if(_sx){ node->src_expr=_sx; } }
        emit(node);
        return;
    } else {
        Token peek_first = lexer_peek(lexer);
        int use_expr = has_operator_ahead(lexer) || peek_first.type == TOKEN_LPAREN ||
            peek_first.type == TOKEN_MINUS || peek_first.type == TOKEN_BANG;
        if (!use_expr && peek_first.type == TOKEN_IDENT &&
            !is_bool_value(peek_first.value) && !is_type_keyword(peek_first.value)) {
            int saved = lexer->current;
            lexer_next(lexer);
            Token peek_second = lexer_peek(lexer);
            lexer->current = saved;
            if (peek_second.type == TOKEN_NEWLINE || peek_second.type == TOKEN_EOF || peek_second.type == TOKEN_LPAREN || peek_second.type == TOKEN_DOT) {
                use_expr = 1;
            }
        }
        if (use_expr) {
            char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
            /* Skip try_parse_sole_call_expr for array.push/pop - let
               collect_expression handle them as inline C expressions */
            if (!(lexer->current + 2 < lexer->count &&
                  lexer->tokens[lexer->current + 1].type == TOKEN_DOT &&
                  lexer->tokens[lexer->current + 2].type == TOKEN_IDENT &&
                  (strcmp(lexer->tokens[lexer->current + 2].value, "push") == 0 ||
                   strcmp(lexer->tokens[lexer->current + 2].value, "pop") == 0))) {
                VarType call_type = TYPE_STRING;
                char *call_cname = NULL;
                if (try_parse_sole_call_expr(lexer, table, &expr, &expr_cap256, 1, &call_type, &call_cname)) {
                    VarType store_type = (call_type == TYPE_VOID) ? TYPE_STRING : call_type;
                    ObjSchema *ret_sc = NULL;
                    if (store_type == TYPE_OBJECT && call_cname[0]) {
                        FuncInfo *cfi = find_funcinfo_by_cname(call_cname);
                        if (!cfi) {
                            for (int i = 0; i < g_func_count; i++) {
                                if (strcmp(g_funcs[i].src, call_cname) == 0 || strcmp(g_funcs[i].name, call_cname) == 0) { cfi = &g_funcs[i]; break; }
                            }
                        }
                        if (cfi && cfi->return_obj_base[0]) ret_sc = obj_lookup(cfi->return_obj_base);
                        if (!ret_sc) {
                            ASTNode *cfn = find_function_node_by_cname(call_cname);
                            if (cfn && cfn->return_obj_base[0]) ret_sc = obj_lookup(cfn->return_obj_base);
                        }
                    }
                    if (ret_sc) {
                        const char *dcname = symbol_table_get_cname(root, mangled);
                        symbol_table_add_locked(root, mangled, TYPE_OBJECT);
                        symbol_table_set_const(root, mangled, 1);
                        
                        ObjSchema ds; objschema_deep_copy(&ds, ret_sc);
                        free(ds.var); ds.var = ltng_strdup(dcname);
                        obj_build_all(&ds);
                        obj_register(dcname, &ds);
                        objschema_free(&ds);
                        ASTNode *node = create_node(NODE_CONST, dcname, expr);
                        node->var_type = TYPE_OBJECT;
                        node->is_expr = 1;
                        node->is_default = 1;
                        emit(node);
                        for (int i = 0; i < ret_sc->count; i++) {
                            char *df = obj_resolve_field_alloc(dcname, ret_sc->fields[i].name);
                            char *stage_base = _ltng_cfmt("__ltng_oret_%s", call_cname);
                            char *sf = obj_resolve_field_alloc(stage_base, ret_sc->fields[i].name);
                            ASTNode *sn = create_node(NODE_SET, df ? df : "", sf ? sf : "");
                            sn->var_type = TYPE_STRING;
                            sn->is_expr = 1;
                            sn->is_variable = 1;
                            emit(sn);
                            free(df); free(stage_base); free(sf);
                        }
                        return;
                    }
                    symbol_table_add_locked(root, mangled, store_type);
                    symbol_table_set_const(root, mangled, 1);
                    if (store_type == TYPE_ARRAY) {
                        symbol_table_set_array_dims(table, mangled, 1, (int[]){0});
                        VarType _ret_et = TYPE_NULL; int _ret_allowed = 0;
                        if (call_cname && infer_function_array_elem_type(call_cname, &_ret_et, &_ret_allowed)) {
                            symbol_table_set_array_elem_type(root, mangled, _ret_et);
                            if (_ret_allowed) symbol_table_set_array_allowed_types(root, mangled, _ret_allowed);
                        } else {
                            symbol_table_set_array_elem_type(root, mangled, TYPE_NULL);
                        }
                        ASTNode *node = create_node(NODE_CONST, mangled, expr);
                        node->var_type = TYPE_ARRAY;
                        node->is_expr = 1;
                        node->is_default = 1;
                        node->array_elem_count = 0;
                        node->array_dim_count = 1;
                        node->array_dims = malloc(sizeof(int)); if(node->array_dims) node->array_dims[0]=0;
                        emit(node);
                        return;
                    }
                    ASTNode *node = create_node(NODE_CONST, mangled, expr);
                    node->var_type = store_type;
                    node->is_expr = 1;
                    node->is_default = 1; /* sole call result */
                    emit(node);
                    return;
                }
            }
            int expr_cap256_2 = 256; VarType expr_type = collect_expression(lexer, table, &expr, &expr_cap256_2, 0, 0, NULL, NULL, NULL, NULL);
            symbol_table_add_locked(root, mangled, expr_type);
            symbol_table_set_const(root, mangled, 1);
            if (expr_type == TYPE_ARRAY) {
                symbol_table_set_array_dims(table, mangled, 1, (int[]){0});
                symbol_table_set_array_elem_type(root, mangled, TYPE_NULL);
                ASTNode *node = create_node(NODE_CONST, mangled, expr);
                node->var_type = TYPE_ARRAY;
                node->is_expr = 1;
                node->array_elem_count = 0;
                node->array_dim_count = 1;
                node->array_dims = malloc(sizeof(int)); if(node->array_dims) node->array_dims[0] = 0;
                emit(node);
                return;
            }
            ASTNode *node = create_node(NODE_CONST, mangled, expr);
            node->var_type = expr_type;
            node->is_expr = 1;
            emit(node);
            return;
        }
        Token typeof_val = {0};
        if (try_parse_typeof(lexer, table, &typeof_val)) {
            if (typeof_val.type == TOKEN_STRING && typeof_val.value && strncmp(typeof_val.value, "\1RT:", 4) == 0) {
                symbol_table_add_locked(root, mangled, TYPE_STRING);
                symbol_table_set_const(root, mangled, 1);
                const char *_tcname = symbol_table_get_cname(table, mangled);
                ASTNode *_tn = create_node(NODE_CONST, _tcname, typeof_val.value + 4);
                _tn->var_type = TYPE_STRING; _tn->is_expr = 1; emit(_tn); return;
            }
            value = typeof_val;
        } else {
            Token peek_check = lexer_peek(lexer);
            if (peek_check.type == TOKEN_IDENT && strcmp(peek_check.value, "typeof") == 0) {
                skip_to_newline(lexer);
                return;
            }
            value = lexer_next(lexer);
            if (value.type != TOKEN_STRING && value.type != TOKEN_INT_LIT &&
                value.type != TOKEN_FLOAT_LIT && value.type != TOKEN_CHAR &&
                !(value.type == TOKEN_IDENT && is_bool_value(value.value))) {
                error_state_add(parser_errors, value.line, value.col,
                    "Expected value after '='");
                skip_to_newline(lexer);
                return;
            }
        }
        if (value.type == TOKEN_CHAR) {
            vtype = TYPE_STRING;
        } else if (value.type == TOKEN_STRING) {
            vtype = TYPE_STRING;
        } else {
            vtype = detect_type(value.value);
        }
    }

    symbol_table_add_locked(root, mangled, vtype);

    symbol_table_set_const(root, mangled, 1);
    const char *cname = symbol_table_get_cname(root, mangled);

    resolve_string_interpolation(&value, table, value.line, value.col);

    ASTNode *node = create_node(NODE_CONST, cname, value.value);
    node->var_type = vtype;

    emit(node);
}


static void _tas_ensure(char **outp, int *cap, int need) {
    if (need < *cap) return;
    int nc = *cap * 2;
    if (nc < need + 1) nc = need + 1;
    char *nb = (char*)realloc(*outp, nc);
    if (!nb) return;
    *outp = nb; *cap = nc;
}
void token_append_source(char **outp, int *pos, int *cap, Token tok) {
    char *out = *outp;
    switch (tok.type) {
        case TOKEN_STRING:
            _tas_ensure(outp, cap, *pos + 2); out = *outp;
            out[(*pos)++] = '"';
            for (const char *p = tok.value; *p; p++) {
                if (*p == '\\' || *p == '"') { _tas_ensure(outp, cap, *pos + 3); out = *outp; out[(*pos)++] = '\\'; out[(*pos)++] = *p; }
                else if (*p == '\n') { _tas_ensure(outp, cap, *pos + 3); out = *outp; out[(*pos)++] = '\\'; out[(*pos)++] = 'n'; }
                else if (*p == '\t') { _tas_ensure(outp, cap, *pos + 3); out = *outp; out[(*pos)++] = '\\'; out[(*pos)++] = 't'; }
                else { _tas_ensure(outp, cap, *pos + 2); out = *outp; out[(*pos)++] = *p; }
            }
            _tas_ensure(outp, cap, *pos + 2); out = *outp;
            out[(*pos)++] = '"';
            out[*pos] = 0;
            break;
        case TOKEN_CHAR:
            STMT_APPEND(*outp, *cap, *pos, "'%s'", tok.value);
            break;
        default:
            if (tok.value[0]) {
                STMT_APPEND(*outp, *cap, *pos, "%s", tok.value);
            } else {
                const char *sym = "";
                switch (tok.type) {
                    case TOKEN_PLUS: sym="+"; break; case TOKEN_MINUS: sym="-"; break;
                    case TOKEN_STAR: sym="*"; break; case TOKEN_SLASH: sym="/"; break;
                    case TOKEN_PERCENT: sym="%"; break; case TOKEN_EQUALS: sym="="; break;
                    case TOKEN_EQ_EQ: sym="=="; break; case TOKEN_BANG_EQ: sym="!="; break;
                    case TOKEN_LT: sym="<"; break; case TOKEN_GT: sym=">"; break;
                    case TOKEN_LT_EQ: sym="<="; break; case TOKEN_GT_EQ: sym=">="; break;
                    case TOKEN_LPAREN: sym="("; break; case TOKEN_RPAREN: sym=")"; break;
                    case TOKEN_LBRACE: sym="{"; break; case TOKEN_RBRACE: sym="}"; break;
                    case TOKEN_COMMA: sym=","; break; case TOKEN_DOT: sym="."; break; case TOKEN_COLON: sym=":"; break;
                    case TOKEN_BANG: sym="!"; break;
                    case TOKEN_AMP_AMP: sym="&&"; break; case TOKEN_PIPE_PIPE: sym="||"; break;
                    case TOKEN_CARET_CARET: sym="^^"; break;
                    case TOKEN_PLUS_PLUS: sym="++"; break; case TOKEN_MINUS_MINUS: sym="--"; break;
                    case TOKEN_PLUS_EQUALS: sym="+="; break; case TOKEN_MINUS_EQUALS: sym="-="; break;
                    case TOKEN_STAR_EQUALS: sym="*="; break; case TOKEN_SLASH_EQUALS: sym="/="; break;
                    case TOKEN_PERCENT_EQUALS: sym="%="; break;
                    default: sym=""; break;
                }
                STMT_APPEND(*outp, *cap, *pos, "%s", sym);
            }
            break;
    }
}

const char *type_name_str(VarType t) {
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
    return "unknown";
}

/* Enforce dtype immutability: a variable cannot change its declared type.
   TYPE_NULL is the exception: a null variable can be assigned any type.
   Numeric types (int/float) are compatible for assignment to preserve
   backward-compatible behavior with numeric promotion/coercion. */
int check_set_type_immutable(SymbolTable *table, const char *mangled,
                                     VarType new_type, int line, int col,
                                     Lexer *lexer) {
    VarType existing = symbol_table_get(table, mangled);
    if (existing != new_type) {
        /* Allow numeric compatibility (int <-> float) */
        if ((existing == TYPE_INT || existing == TYPE_FLOAT || existing == TYPE_NUM) &&
            (new_type == TYPE_INT || new_type == TYPE_FLOAT || new_type == TYPE_NUM)) {
            return 1;
        }
        /* char and string are closely related in this runtime */
        if ((existing == TYPE_CHAR || existing == TYPE_STRING) &&
            (new_type == TYPE_CHAR || new_type == TYPE_STRING)) {
            return 1;
        }
        /* A locked variable cannot change dtype arbitrarily. */
        if (symbol_table_get_locked(table, mangled)) {
            char *msg = _ltng_cfmt("Cannot change type of locked variable '%s' from %s to %s", mangled, type_name_str(existing), type_name_str(new_type));
            error_state_add(parser_errors, line, col, msg ? msg : "");
            free(msg);
            skip_to_newline(lexer);
            return 0;
        }
        /* An unlocked variable may change its dtype freely via set. */
        return 1;
    }
    return 1;
}

void parse_set(Lexer *lexer, SymbolTable *table) {
    Token set_tok = lexer_next(lexer);

    Token name = lexer_next(lexer);
    if (!token_is_name(name)) {
        error_state_add(parser_errors, set_tok.line, set_tok.col + 4,
            "Expected variable name after 'set'");
        skip_to_newline(lexer);
        return;
    }

    if (is_ltng_reserved(name.value)) {
        error_state_add(parser_errors, name.line, name.col,
            "Cannot use reserved word as variable name");
        skip_to_newline(lexer);
        return;
    }

    char *mangled = mangle_name_alloc(name.value);

    if (!symbol_table_has(table, mangled)) {
        error_state_add(parser_errors, name.line, name.col,
            "Variable not declared");
        skip_to_newline(lexer);
        return;
    }

    if (symbol_table_is_const(table, mangled)) {
        error_state_add(parser_errors, name.line, name.col,
            "Cannot assign to constant");
        skip_to_newline(lexer);
        return;
    }

    const char *cname = symbol_table_get_cname(table, mangled);
    Token op_tok = lexer_next(lexer);
    if (op_tok.type == TOKEN_LBRACKET) {
        /* Object bracket property assignment: set o["key"] = expr */
        {
            VarType _ovt = symbol_table_get(table, mangled);
            ObjSchema *_osc2 = obj_lookup(cname); if(!_osc2) _osc2 = obj_lookup(mangled);
            int _is_param_base = symbol_table_is_param(table, mangled);
            const char *_cname2 = (cname && cname[0]) ? cname : mangled;
            Token _bk1 = lexer_peek(lexer);
            if ((_ovt != TYPE_ARRAY || _is_param_base) && _bk1.type == TOKEN_STRING) {
                Token _k = lexer_next(lexer);
                if (lexer_peek(lexer).type != TOKEN_RBRACKET) {
                    error_state_add(parser_errors, _k.line, _k.col, "Expected ']' after object key");
                    skip_to_newline(lexer); free(mangled); return;
                }
                lexer_next(lexer); /* ] */
                Token eq = lexer_next(lexer);
                if (eq.type != TOKEN_EQUALS) {
                    error_state_add(parser_errors, eq.line, eq.col, "Expected '=' in object property assignment");
                    skip_to_newline(lexer); free(mangled); return;
                }
                int _rsi = lexer->current;
                Token _rst = lexer_peek(lexer);
                char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
                VarType et = collect_expression(lexer, table, &expr, &expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                char *_rhs_src = NULL;
                if (lexer->source && _rst.line > 0 && lexer->current > _rsi) {
                    Token _r_end = lexer->tokens[lexer->current];
                    char *_rs_raw = ltng_src_slice(lexer->source, _rst.line, _rst.col, _r_end.line, _r_end.col);
                    _rhs_src = ltng_trim_ws_dup_stmt(_rs_raw);
                    free(_rs_raw);
                }
                if (_osc2 && !_is_param_base) {
                    char *fv = obj_resolve_field_alloc(cname, _k.value);
                    VarType ftype = TYPE_STRING;
                    for (int oi=0; oi<_osc2->count; oi++) { if (strcmp(_osc2->fields[oi].name,_k.value)==0){ ftype=_osc2->fields[oi].type; break; } }
                    ASTNode *sn = create_node(NODE_SET, fv, expr);
                    sn->var_type = ftype;
                    sn->is_expr = 1;
                    emit(sn);
                    free(fv);
                } else {
                    /* no-schema / ambiguous param: runtime object/array key set */
                    ASTNode *sn = create_node(NODE_SET, _cname2, expr);
                    sn->var_type = (et != TYPE_NULL) ? et : TYPE_STRING;
                    sn->is_expr = 1;
                    char *_ek = obj_key_c_escape_stmt(_k.value);
                    char *_kexpr_c = _ltng_cfmt("\"%s\"", _ek ? _ek : "");
                    free(_ek);
                    sn->obj_key_expr = _kexpr_c ? _kexpr_c : ltng_strdup("\"\"");
                    sn->obj_key_ambig_param = _is_param_base ? 1 : 0;
                    /* key source for interp: quoted literal */
                    char *_ks = _ltng_cfmt("\"%s\"", obj_key_c_escape_stmt(_k.value)); /* small leak-free? no - helper allocs */
                    /* build key src without double alloc mess */
                    free(_ks);
                    {
                        char *_ek2 = obj_key_c_escape_stmt(_k.value);
                        sn->obj_key_src_expr = _ltng_cfmt("\"%s\"", _ek2 ? _ek2 : "");
                        free(_ek2);
                    }
                    /* RHS unwrap: bare ident param/local should pass through as C char* slot when source is bare ident */
                    if (_rhs_src && ltng_is_bare_ident_src_stmt(_rhs_src)) {
                        char *_rm = mangle_name_alloc(_rhs_src);
                        const char *_rcn = symbol_table_get_cname(table, _rm);
                        if (!_rcn || !_rcn[0]) _rcn = _rm;
                        char *_uid = ltng_unwrap_num_ident_stmt(sn->value);
                        int _is_same = (sn->value && strcmp(sn->value, _rcn) == 0);
                        if (_uid || _is_same) {
                            free(sn->value);
                            sn->value = ltng_strdup(_rcn);
                            sn->var_type = TYPE_STRING;
                        } else {
                            if (et == TYPE_STRING || et == TYPE_CHAR || et == TYPE_NULL) sn->var_type = TYPE_STRING;
                        }
                        if (_uid) free(_uid);
                        free(_rm);
                    } else if ((sn->value && (strncmp(sn->value, "_ltng_add_sn(", 13) == 0 || strncmp(sn->value, "_ltng_concat_dyn(", 18) == 0)) || et == TYPE_CHAR || et == TYPE_NULL) {
                        sn->var_type = TYPE_STRING;
                    }
                    if (_rhs_src && _rhs_src[0]) sn->rhs_src_expr = ltng_strdup(_rhs_src);
                    emit(sn);
                }
                free(_rhs_src);
                free(expr); free(mangled);
                return;
            }
            /* Object computed bracket property assignment: set o[k] = expr (string key var, '=' only) */
            if ((_ovt != TYPE_ARRAY || _is_param_base) && _bk1.type == TOKEN_IDENT &&
                lexer->current + 1 < lexer->count && lexer->tokens[lexer->current + 1].type == TOKEN_RBRACKET) {
                char *_km = mangle_name_alloc(_bk1.value);
                VarType _kvt = symbol_table_get(table, _km);
                int _k_is_str = (_kvt == TYPE_STRING || _kvt == TYPE_CHAR);
                int _k_ok = _k_is_str || symbol_table_is_param(table, _km);
                free(_km);
                if (_k_ok) {
                    Token _k = lexer_next(lexer);
                    if (lexer_peek(lexer).type != TOKEN_RBRACKET) {
                        error_state_add(parser_errors, _k.line, _k.col, "Expected ']' after object key");
                        skip_to_newline(lexer); free(mangled); return;
                    }
                    lexer_next(lexer); /* ] */
                    Token eq = lexer_next(lexer);
                    if (eq.type != TOKEN_EQUALS) {
                        error_state_add(parser_errors, eq.line, eq.col, "Expected '=' in object property assignment");
                        skip_to_newline(lexer); free(mangled); return;
                    }
                    int _rsi = lexer->current;
                    Token _rst = lexer_peek(lexer);
                    char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
                    VarType et = collect_expression(lexer, table, &expr, &expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                    char *_rhs_src = NULL;
                    if (lexer->source && _rst.line > 0 && lexer->current > _rsi) {
                        Token _r_end = lexer->tokens[lexer->current];
                        char *_rs_raw = ltng_src_slice(lexer->source, _rst.line, _rst.col, _r_end.line, _r_end.col);
                        _rhs_src = ltng_trim_ws_dup_stmt(_rs_raw);
                        free(_rs_raw);
                    }
                    char *_km2 = mangle_name_alloc(_k.value);
                    const char *_kcn = symbol_table_get_cname(table, _km2);
                    if (!_kcn || !_kcn[0]) _kcn = _km2;
                    ASTNode *sn = create_node(NODE_SET, _cname2, expr);
                    sn->var_type = (et != TYPE_NULL) ? et : TYPE_STRING;
                    sn->is_expr = 1;
                    sn->obj_key_expr = ltng_strdup(_kcn);
                    sn->obj_key_ambig_param = _is_param_base ? 1 : 0;
                    sn->obj_key_src_expr = ltng_trim_ws_dup_stmt(_k.value);
                    if (_rhs_src && ltng_is_bare_ident_src_stmt(_rhs_src)) {
                        char *_rm = mangle_name_alloc(_rhs_src);
                        const char *_rcn = symbol_table_get_cname(table, _rm);
                        if (!_rcn || !_rcn[0]) _rcn = _rm;
                        char *_uid = ltng_unwrap_num_ident_stmt(sn->value);
                        int _is_same = (sn->value && strcmp(sn->value, _rcn) == 0);
                        if (_uid || _is_same) {
                            free(sn->value);
                            sn->value = ltng_strdup(_rcn);
                            sn->var_type = TYPE_STRING;
                        } else {
                            if (et == TYPE_STRING || et == TYPE_CHAR || et == TYPE_NULL) sn->var_type = TYPE_STRING;
                        }
                        if (_uid) free(_uid);
                        free(_rm);
                    } else if ((sn->value && (strncmp(sn->value, "_ltng_add_sn(", 13) == 0 || strncmp(sn->value, "_ltng_concat_dyn(", 18) == 0)) || et == TYPE_CHAR || et == TYPE_NULL) {
                        sn->var_type = TYPE_STRING;
                    }
                    if (_rhs_src && _rhs_src[0]) sn->rhs_src_expr = ltng_strdup(_rhs_src);
                    emit(sn);
                    free(_km2);
                    free(_rhs_src);
                    free(expr); free(mangled);
                    return;
                }
            }
            /* 4B: general string expression key for object-known non-array targets (and param bases) */
            if ((_ovt != TYPE_ARRAY && (obj_lookup(cname) || _ovt == TYPE_OBJECT)) || _is_param_base) {
                Token _bkpeek = lexer_peek(lexer);
                int _maybe_num_key = (_bkpeek.type == TOKEN_INT_LIT || _bkpeek.type == TOKEN_FLOAT_LIT);
                if (!_maybe_num_key && _bkpeek.type == TOKEN_IDENT) {
                    char *_kmn = mangle_name_alloc(_bkpeek.value);
                    if (!symbol_table_is_param(table, _kmn)) {
                        VarType _kvtn = symbol_table_get(table, _kmn);
                        if (_kvtn == TYPE_INT || _kvtn == TYPE_FLOAT || _kvtn == TYPE_NUM) _maybe_num_key = 1;
                    }
                    free(_kmn);
                }
                if (_maybe_num_key && !_is_param_base) {
                    /* likely numeric index on dynamic var; fall through to array/index handling */
                } else if (_maybe_num_key && _is_param_base && _ovt == TYPE_ARRAY) {
                    /* numeric key on array-param: fall through to existing array set path */
                } else {
                Token _kst = lexer_peek(lexer);
                char *_kexpr = (char*)malloc(256); int _kcap=256; if(_kexpr) _kexpr[0]=0;
                VarType _kvt2 = collect_expression(lexer, table, &_kexpr, &_kcap, 1, 0, NULL, NULL, NULL, NULL);
                Token _k_end = lexer_peek(lexer);
                char *_ksrc = NULL;
                if (lexer->source && _kst.line > 0 && _k_end.line > 0) {
                    char *_ksrc_raw = ltng_src_slice(lexer->source, _kst.line, _kst.col, _k_end.line, _k_end.col);
                    _ksrc = ltng_trim_ws_dup_stmt(_ksrc_raw);
                    free(_ksrc_raw);
                }
                if (lexer_peek(lexer).type != TOKEN_RBRACKET) {
                    error_state_add(parser_errors, name.line, name.col, "Expected ']' after object key expression");
                    free(_kexpr); free(_ksrc); free(mangled); skip_to_newline(lexer); return;
                }
                lexer_next(lexer); /* ] */
                if (!_is_param_base && _kvt2 != TYPE_STRING && _kvt2 != TYPE_CHAR && _kvt2 != TYPE_NULL) {
                    error_state_add(parser_errors, name.line, name.col, "Object computed key must be a string expression");
                    free(_kexpr); free(_ksrc); free(mangled); skip_to_newline(lexer); return;
                }
                Token eq = lexer_next(lexer);
                if (eq.type != TOKEN_EQUALS) {
                    error_state_add(parser_errors, eq.line, eq.col, "Expected '=' in object property assignment");
                    free(_kexpr); free(_ksrc); free(mangled); skip_to_newline(lexer); return;
                }
                int _rsi = lexer->current;
                Token _rst = lexer_peek(lexer);
                char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
                VarType et = collect_expression(lexer, table, &expr, &expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                char *_rhs_src = NULL;
                if (lexer->source && _rst.line > 0 && lexer->current > _rsi) {
                    Token _r_end = lexer->tokens[lexer->current];
                    char *_rs_raw = ltng_src_slice(lexer->source, _rst.line, _rst.col, _r_end.line, _r_end.col);
                    _rhs_src = ltng_trim_ws_dup_stmt(_rs_raw);
                    free(_rs_raw);
                }
                ASTNode *sn = create_node(NODE_SET, _cname2, expr);
                sn->var_type = (et != TYPE_NULL) ? et : TYPE_STRING;
                sn->is_expr = 1;
                if (_is_param_base) {
                    char *_kstr = ltng_kstr_expr_stmt(_kexpr ? _kexpr : "\"\"", _kvt2);
                    sn->obj_key_expr = _kstr ? _kstr : ltng_strdup("\"\"");
                    sn->obj_key_ambig_param = 1;
                } else {
                    sn->obj_key_expr = ltng_strdup(_kexpr ? _kexpr : "\"\"");
                    sn->obj_key_ambig_param = 0;
                }
                if (_ksrc && _ksrc[0]) sn->obj_key_src_expr = ltng_strdup(_ksrc);
                if (_rhs_src && ltng_is_bare_ident_src_stmt(_rhs_src)) {
                    char *_rm = mangle_name_alloc(_rhs_src);
                    const char *_rcn = symbol_table_get_cname(table, _rm);
                    if (!_rcn || !_rcn[0]) _rcn = _rm;
                    char *_uid = ltng_unwrap_num_ident_stmt(sn->value);
                    int _is_same = (sn->value && strcmp(sn->value, _rcn) == 0);
                    if (_uid || _is_same) {
                        free(sn->value);
                        sn->value = ltng_strdup(_rcn);
                        sn->var_type = TYPE_STRING;
                    } else {
                        if (et == TYPE_STRING || et == TYPE_CHAR || et == TYPE_NULL) sn->var_type = TYPE_STRING;
                    }
                    if (_uid) free(_uid);
                    free(_rm);
                } else if ((sn->value && (strncmp(sn->value, "_ltng_add_sn(", 13) == 0 || strncmp(sn->value, "_ltng_concat_dyn(", 18) == 0)) || et == TYPE_CHAR || et == TYPE_NULL) {
                    sn->var_type = TYPE_STRING;
                }
                if (_rhs_src && _rhs_src[0]) sn->rhs_src_expr = ltng_strdup(_rhs_src);
                emit(sn);
                free(_kexpr); free(_ksrc); free(_rhs_src); free(expr); free(mangled);
                return;
                }
            }
        }
        /* Array element assignment: set x[i] = expr, set x[i][j] = expr, etc. */
        if (symbol_table_get(table, mangled) != TYPE_ARRAY) {
            error_state_add(parser_errors, name.line, name.col,
                "Cannot index non-array variable");
            skip_to_newline(lexer);
            return;
        }
        /* Parse index expressions */
        int idx_cap_ie = 4, index_count = 0;
        char **index_exprs = (char**)malloc(idx_cap_ie * sizeof(char*));
        if (!index_exprs) { error_state_add(parser_errors, op_tok.line, op_tok.col, "Out of memory"); skip_to_newline(lexer); return; }
        /* op_tok is first '[' already consumed */
        while (1) {
            if (index_count >= idx_cap_ie) {
                int nc = idx_cap_ie * 2;
                char **nb = (char**)realloc(index_exprs, nc * sizeof(char*));
                if (!nb) { for(int _i=0;_i<index_count;_i++) free(index_exprs[_i]); free(index_exprs); skip_to_newline(lexer); return; }
                index_exprs = nb; idx_cap_ie = nc;
            }
            index_exprs[index_count] = (char*)malloc(256);
            if (!index_exprs[index_count]) { for(int _i=0;_i<index_count;_i++) free(index_exprs[_i]); free(index_exprs); skip_to_newline(lexer); return; }
            index_exprs[index_count][0] = 0;
            {
                Token _ip = lexer_peek(lexer);
                if (_ip.type == TOKEN_STRING || _ip.type == TOKEN_CHAR ||
                    (_ip.type == TOKEN_IDENT && (strcmp(_ip.value, "true")==0 || strcmp(_ip.value, "false")==0 || strcmp(_ip.value, "null")==0))) {
                    error_state_add(parser_errors, _ip.line, _ip.col, "Array index must be numeric");
                } else if (_ip.type == TOKEN_IDENT) {
                    Token _nxt_idx = (lexer->current + 1 < lexer->count) ? lexer->tokens[lexer->current + 1] : _ip;
                    if (_nxt_idx.type == TOKEN_RBRACKET) {
                        char *_im = mangle_name_alloc(_ip.value);
                        VarType _ivt = symbol_table_get(table, _im);
                        int _ilk = symbol_table_get_locked(table, _im);
                        free(_im);
                        if (_ilk && _ivt != TYPE_INT && _ivt != TYPE_FLOAT && _ivt != TYPE_NUM) {
                            error_state_add(parser_errors, _ip.line, _ip.col, "Array index must be numeric");
                        }
                    }
                }
            }
            int _idx_ts_cap256 = 256; VarType _idx_ts = collect_expression(lexer, table, &index_exprs[index_count], &_idx_ts_cap256, 1, 0, NULL, NULL, NULL, NULL);
            if (_idx_ts == TYPE_ARRAY) {
                Token _rb2 = lexer_peek(lexer);
                error_state_add(parser_errors, _rb2.line, _rb2.col, "Array index must be numeric");
            }
            index_count++;
            Token rb = lexer_next(lexer);
            if (rb.type != TOKEN_RBRACKET) {
                error_state_add(parser_errors, rb.line, rb.col,
                    "Expected ']' after array index");
                skip_to_newline(lexer);
                for(int _i=0;_i<index_count;_i++) free(index_exprs[_i]);
                free(index_exprs);
                return;
            }
            Token nxt = lexer_peek(lexer);
            if (nxt.type == TOKEN_LBRACKET) {
                lexer_next(lexer); /* consume '[' */
                op_tok = nxt;
                continue;
            }
            break;
        }
        /* Expect '=' or a compound assignment operator, or .field for object element */
        Token eq = lexer_next(lexer);
        char compound_op = 0;
        const char *_field_set_name = "";
        int _is_field_set = 0;
        if (eq.type == TOKEN_DOT) {
            Token fn_tok = lexer_next(lexer);
            if (token_is_name(fn_tok) && fn_tok.value) { _field_set_name = fn_tok.value; }
            _is_field_set = 1;
            eq = lexer_next(lexer);
        }
        if (eq.type == TOKEN_PLUS_EQUALS || eq.type == TOKEN_MINUS_EQUALS ||
            eq.type == TOKEN_STAR_EQUALS || eq.type == TOKEN_SLASH_EQUALS ||
            eq.type == TOKEN_PERCENT_EQUALS) {
            compound_op = eq.type == TOKEN_PLUS_EQUALS ? '+' :
                          eq.type == TOKEN_MINUS_EQUALS ? '-' :
                          eq.type == TOKEN_STAR_EQUALS ? '*' :
                          eq.type == TOKEN_SLASH_EQUALS ? '/' : '%';
        } else if (eq.type != TOKEN_EQUALS && eq.type != TOKEN_TO) {
            error_state_add(parser_errors, eq.line, eq.col,
                "Expected '=' or compound operator after array index in set statement");
            skip_to_newline(lexer);
            for(int _ie=0;_ie<index_count;_ie++) free(index_exprs[_ie]);
            free(index_exprs);
            return;
        }
        /* Parse RHS expression */
        char *rhs_expr = (char*)malloc(256); int rhs_expr_cap256 = 256; if(rhs_expr) rhs_expr[0]=0;
        VarType rhs_type = TYPE_NULL;
        if (lexer_peek(lexer).type == TOKEN_LBRACE) {
            static int _aset_obj_ctr = 0;
            char *_tn = _ltng_cfmt("__aset_obj_%d", ++_aset_obj_ctr);
            char *_tm = mangle_name_alloc(_tn ? _tn : "__aset_obj");
            free(_tn);
            lexer_next(lexer);
            parse_object_literal(lexer, table, _tm, 0, 0);
            const char *_cn = symbol_table_get_cname(table, _tm);
            SNPRINTF_FULL(rhs_expr, (int){0}, "%s", _cn);
            rhs_type = TYPE_OBJECT;
            free(_tm);
        } else {
            rhs_type = collect_expression(lexer, table, &rhs_expr, &rhs_expr_cap256, 0, 0, NULL, NULL, NULL, NULL);
        }
        VarType assign_type = rhs_type;
        if (_is_field_set) {
            int dim_count = 0; int *dims = NULL;
            int have_dims = symbol_table_get_array_dims(table, mangled, &dims, &dim_count);
            char *lenname = _ltng_cfmt("%s__ah->len", mangled);
            if (!have_dims || dim_count <= 0) { dim_count = 1; dims = malloc(sizeof(int)); if(dims) dims[0]=0; have_dims=0; }
            if (index_count != dim_count) {
                char *errmsg = _ltng_cfmt("Array '%s' has %d dimension(s) but %d index(es) were given", name.value, dim_count, index_count);
                error_state_add(parser_errors, name.line, name.col, errmsg ? errmsg : "");
                free(errmsg);
                if (!have_dims) free(dims);
                for(int _ie=0;_ie<index_count;_ie++) free(index_exprs[_ie]);
                free(index_exprs); free(rhs_expr); free(lenname);
                return;
            }
            char *idx_code = (char*)malloc(256); if(idx_code) idx_code[0]=0; int idx_code_cap = 256; int ipos = 0;
            STMT_APPEND(idx_code, idx_code_cap, ipos, "({ ");
            for (int d = 0; d < index_count; d++) {
                if (dim_count == 1) {
                    STMT_APPEND(idx_code, idx_code_cap, ipos,
                        "int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%s); if (__i%d < 0 || __i%d >= %s) __i%d = %s; ",
                        d, index_exprs[d], d, d, d, d, d, lenname, d, d, lenname, d, lenname);
                } else {
                    STMT_APPEND(idx_code, idx_code_cap, ipos,
                        "int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%d); ",
                        d, index_exprs[d], d, d, d, d, d, dims[d]);
                }
            }
            STMT_APPEND(idx_code, idx_code_cap, ipos, "int __idx = __i0");
            for (int d = 1; d < index_count; d++) STMT_APPEND(idx_code, idx_code_cap, ipos, "; __idx = __idx * %d + __i%d", dims[d], d);
            STMT_APPEND(idx_code, idx_code_cap, ipos, "; __idx; })");
            if (!have_dims) free(dims);
            free(lenname);
            ASTNode *node = create_node(NODE_ARRAY_FIELD_SET, cname, _field_set_name);
            { free(node->array_index); node->array_index = ltng_strdup(idx_code); }
            node->for_start = ltng_strdup(rhs_expr); /* RHS c expr */
            node->var_type = rhs_type;
            node->is_expr = 1;
            emit(node);
            for(int _ie=0;_ie<index_count;_ie++) free(index_exprs[_ie]);
            free(index_exprs); free(rhs_expr);
            return;
        }
        if (compound_op) {
            /* Expand `set arr[i] += rhs` into a normal element assignment using
               the current typed element value. */
            VarType cet = symbol_table_get_array_elem_type(table, mangled);
            int *cdims = NULL; int ccount = 0;
            int chave = symbol_table_get_array_dims(table, mangled, &cdims, &ccount);
            if (!chave || ccount <= 0) { ccount = 1; cdims = malloc(sizeof(int)); if (cdims) cdims[0] = 0; chave = 0; }
            if (ccount != index_count) {
                char *errmsg = _ltng_cfmt("Array '%s' has %d dimension(s) but %d index(es) were given", name.value, ccount, index_count);
                error_state_add(parser_errors, name.line, name.col, errmsg ? errmsg : "");
                free(errmsg);
                if (!chave) free(cdims);
                for(int _ie=0;_ie<index_count;_ie++) free(index_exprs[_ie]);
                free(index_exprs);
                return;
            }
            char *clenname = _ltng_cfmt("%s__ah->len", mangled);
            char *carrname = _ltng_cfmt("%s__ah->d", mangled);
            char *cidx = (char*)malloc(256); if(cidx)cidx[0]=0; int cidx_cap = 256;
            int cpos = 0; SNPRINTF_FULL(cidx, cidx_cap, "({ "); cpos = (int)strlen(cidx);
            for (int d = 0; d < index_count; d++) {
                if (ccount == 1)
                    STMT_APPEND(cidx, cidx_cap, cpos,
                        "int __ci%d = (int)(%s); __ci%d = __ci%d > 0 ? __ci%d - 1 : __ci%d + (%s); if (__ci%d < 0 || __ci%d >= %s) __ci%d = %s; ",
                        d, index_exprs[d], d, d, d, d, clenname, d, d, clenname, d, clenname);
                else
                    STMT_APPEND(cidx, cidx_cap, cpos,
                        "int __ci%d = (int)(%s); __ci%d = __ci%d > 0 ? __ci%d - 1 : __ci%d + (%d); ",
                        d, index_exprs[d], d, d, d, d, cdims[d]);
            }
            STMT_APPEND(cidx, cidx_cap, cpos, "int __cidx = __ci0");
            for (int d = 1; d < index_count; d++)
                STMT_APPEND(cidx, cidx_cap, cpos, "; __cidx = __cidx * %d + __ci%d", cdims[d], d);
            STMT_APPEND(cidx, cidx_cap, cpos, "; __cidx; })");
            if (!chave) free(cdims);

            char *curexpr=(char*)malloc(256); char *combined=(char*)malloc(256); if(curexpr)curexpr[0]=0; if(combined)combined[0]=0;
            if (cet == TYPE_INT) {
                SNPRINTF_FULL(curexpr, (int){0},
                    "({ const char *__ltng_cur = _ltng_arr_get(%s, %s, %s); atoll(__ltng_cur ? __ltng_cur : \"\"); })",
                    carrname, clenname, cidx);
            } else if (cet == TYPE_FLOAT || cet == TYPE_NUM) {
                SNPRINTF_FULL(curexpr, (int){0},
                    "({ const char *__ltng_cur = _ltng_arr_get(%s, %s, %s); atof(__ltng_cur ? __ltng_cur : \"\"); })",
                    carrname, clenname, cidx);
            } else if (cet == TYPE_BOOL) {
                SNPRINTF_FULL(curexpr, (int){0},
                    "({ const char *__ltng_cur = _ltng_arr_get(%s, %s, %s); (__ltng_cur && (__ltng_cur[0]=='t' || __ltng_cur[0]=='T' || __ltng_cur[0]=='1')) ? 1 : 0; })",
                    carrname, clenname, cidx);
            } else {
                SNPRINTF_FULL(curexpr, (int){0}, "_ltng_arr_get(%s, %s, %s)", carrname, clenname, cidx);
            }
            if (cet == TYPE_STRING && compound_op == '+') {
                SNPRINTF_FULL(combined, (int){0}, "_ltng_add_sn(%s, %s)", curexpr, rhs_expr);
            } else if (compound_op == '/' || compound_op == '%') {
                if ((cet == TYPE_FLOAT || cet == TYPE_NUM) && compound_op == '%')
                    SNPRINTF_FULL(combined, (int){0},
                        "fmod(%s, (%s) == 0.0 ? 1.0 : (%s))", curexpr, rhs_expr, rhs_expr);
                else if (cet == TYPE_FLOAT || cet == TYPE_NUM)
                    SNPRINTF_FULL(combined, (int){0},
                        "((%s) == 0.0 ? 0.0 : (%s) / (%s))", rhs_expr, curexpr, rhs_expr);
                else if (compound_op == '%')
                    SNPRINTF_FULL(combined, (int){0},
                        "((%s) == 0 ? 0 : ((long long)(%s) %% (long long)(%s)))", rhs_expr, curexpr, rhs_expr);
                else
                    SNPRINTF_FULL(combined, (int){0},
                        "((%s) == 0 ? 0 : ((long long)(%s) / (long long)(%s)))", rhs_expr, curexpr, rhs_expr);
            } else {
                SNPRINTF_FULL(combined, (int){0}, "(%s %c %s)", curexpr, compound_op, rhs_expr);
            }
            SNPRINTF_FULL(rhs_expr, (int){0}, "%s", combined);
        }
        /* Schema/type check before coercion */
        {
            VarType _cur_et = symbol_table_get_array_elem_type(table, mangled);
            int _cur_at = symbol_table_get_array_allowed_types(table, mangled);
            if (provably_incompatible_array_elem(_cur_et, _cur_at, symbol_table_get_locked(table, mangled), assign_type, rhs_expr)) {
                error_state_add(parser_errors, op_tok.line, op_tok.col, "Incompatible value type for locked array element");
                free(rhs_expr);
                for(int _ie=0;_ie<index_count;_ie++) free(index_exprs[_ie]);
                free(index_exprs);
                return;
            }
        }
        /* Homogeneous arrays keep their inferred element type: a single element
           assignment coerces the value instead of de-typing every element. Dynamic
           (untyped) arrays keep their raw value semantics. (Step 4) */
        {
            VarType cur_et = symbol_table_get_array_elem_type(table, mangled);
            if (cur_et == TYPE_INT || cur_et == TYPE_FLOAT || cur_et == TYPE_NUM || cur_et == TYPE_BOOL) {
                char *coerced = (char*)malloc(256); if(coerced) coerced[0]=0;
                int rhs_is_text = (rhs_type == TYPE_STRING || rhs_type == TYPE_CHAR ||
                                   rhs_type == TYPE_OBJECT || rhs_type == TYPE_ARRAY ||
                                   rhs_type == TYPE_NULL || rhs_type == TYPE_VOID);
                if (cur_et == TYPE_INT) {
                    if (rhs_is_text)
                        SNPRINTF_FULL(coerced, (int){0},
                                 "({ const char *__ltng_rhs = (%s); atoll(__ltng_rhs ? __ltng_rhs : \"\"); })", rhs_expr);
                    else
                        SNPRINTF_FULL(coerced, (int){0}, "(long long)(%s)", rhs_expr);
                } else if (cur_et == TYPE_FLOAT || cur_et == TYPE_NUM) {
                    if (rhs_is_text)
                        SNPRINTF_FULL(coerced, (int){0},
                                 "({ const char *__ltng_rhs = (%s); atof(__ltng_rhs ? __ltng_rhs : \"\"); })", rhs_expr);
                    else
                        SNPRINTF_FULL(coerced, (int){0}, "(double)(%s)", rhs_expr);
                } else { /* TYPE_BOOL */
                    if (rhs_is_text)
                        SNPRINTF_FULL(coerced, (int){0},
                                 "({ const char *__ltng_rhs = (%s); (__ltng_rhs && (__ltng_rhs[0]=='t' || __ltng_rhs[0]=='T' || __ltng_rhs[0]=='1')) ? 1 : 0; })", rhs_expr);
                    else
                        SNPRINTF_FULL(coerced, (int){0}, "((%s) ? 1 : 0)", rhs_expr);
                }
                SNPRINTF_FULL(rhs_expr, (int){0}, "%s", coerced);
                assign_type = cur_et;
            } else {
                /* Dynamic array: preserve numeric/bool formatting when known. */
                if (rhs_type != TYPE_INT && rhs_type != TYPE_FLOAT && rhs_type != TYPE_NUM && rhs_type != TYPE_BOOL)
                    assign_type = TYPE_STRING;
            }
        }

        /* Get array dimensions */
        int dim_count = 0;
        int *dims = NULL;
        int have_dims = symbol_table_get_array_dims(table, mangled, &dims, &dim_count);
        char *lenname = _ltng_cfmt("%s__ah->len", mangled);
        if (!have_dims || dim_count <= 0) {
            dim_count = 1;
            dims = malloc(sizeof(int));
            if (dims) dims[0] = 0;
            have_dims = 0;
        }
        if (index_count != dim_count) {
            char *errmsg = _ltng_cfmt("Array '%s' has %d dimension(s) but %d index(es) were given", name.value, dim_count, index_count);
            error_state_add(parser_errors, name.line, name.col, errmsg ? errmsg : "");
            free(errmsg);
            if (!have_dims) free(dims);
            for(int _ie=0;_ie<index_count;_ie++) free(index_exprs[_ie]);
            free(index_exprs);
            return;
        }

        /* Build index computation C code into array_index field */
        char *idx_code = (char*)malloc(256); if(idx_code) idx_code[0]=0; int idx_code_cap = 256;
        int ipos = 0;
        STMT_APPEND(idx_code, idx_code_cap, ipos, "({ ");
        for (int d = 0; d < index_count; d++) {
            if (dim_count == 1) {
                STMT_APPEND(idx_code, idx_code_cap, ipos,
                    "int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%s); if (__i%d < 0 || __i%d >= %s) __i%d = %s; ",
                    d, index_exprs[d], d, d, d, d, d, lenname, d, d, lenname, d, lenname);
            } else {
                STMT_APPEND(idx_code, idx_code_cap, ipos,
                    "int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%d); ",
                    d, index_exprs[d], d, d, d, d, d, dims[d]);
            }
        }
        STMT_APPEND(idx_code, idx_code_cap, ipos, "int __idx = __i0");
        for (int d = 1; d < index_count; d++) {
            STMT_APPEND(idx_code, idx_code_cap, ipos,
                "; __idx = __idx * %d + __i%d", dims[d], d);
        }
        STMT_APPEND(idx_code, idx_code_cap, ipos, "; __idx; })");
        if (!have_dims) free(dims);

        ASTNode *node = create_node(NODE_ARRAY_SET, cname, rhs_expr);
        { free(node->array_index); node->array_index = ltng_strdup(idx_code); }
        node->var_type = assign_type;
        node->is_expr = 1;
        emit(node);
        for(int _ie=0;_ie<index_count;_ie++) free(index_exprs[_ie]);
        free(index_exprs);
        return;
    }
    if (op_tok.type == TOKEN_PLUS_EQUALS || op_tok.type == TOKEN_MINUS_EQUALS ||
        op_tok.type == TOKEN_STAR_EQUALS || op_tok.type == TOKEN_SLASH_EQUALS ||
        op_tok.type == TOKEN_PERCENT_EQUALS) {
        char opchar = op_tok.type == TOKEN_PLUS_EQUALS ? '+' :
                       op_tok.type == TOKEN_MINUS_EQUALS ? '-' :
                       op_tok.type == TOKEN_STAR_EQUALS ? '*' :
                       op_tok.type == TOKEN_SLASH_EQUALS ? '/' : '%';
        /* collect raw RHS source (not C-ified) to avoid double-parse issues */
        int expr_rhs_src_cap = 256;
        char *expr_rhs_src = (char*)malloc(expr_rhs_src_cap); if(expr_rhs_src) expr_rhs_src[0]=0;
        int rpos = 0;
        int _rhs_paren=0, _rhs_brack=0, _rhs_brace=0;
        while (lexer->current < lexer->count) {
            Token rt = lexer->tokens[lexer->current];
            if (rt.type == TOKEN_NEWLINE || rt.type == TOKEN_EOF) break;
            if (rt.type == TOKEN_RBRACE && _rhs_paren==0 && _rhs_brack==0 && _rhs_brace==0) break;
            if (rt.type == TOKEN_LPAREN) _rhs_paren++;
            else if (rt.type == TOKEN_RPAREN) { if (_rhs_paren>0) _rhs_paren--; }
            else if (rt.type == TOKEN_LBRACKET) _rhs_brack++;
            else if (rt.type == TOKEN_RBRACKET) { if (_rhs_brack>0) _rhs_brack--; }
            else if (rt.type == TOKEN_LBRACE) _rhs_brace++;
            else if (rt.type == TOKEN_RBRACE) { if (_rhs_brace>0) _rhs_brace--; }
            if (rpos > 0) { STMT_APPEND(expr_rhs_src, expr_rhs_src_cap, rpos, " "); }
            token_append_source(&expr_rhs_src, &rpos, &expr_rhs_src_cap, rt);
            lexer->current++;
        }
        expr_rhs_src[rpos] = '\0';
        char *full_expr = (char*)malloc(256); if(full_expr) full_expr[0]=0;
        SNPRINTF_FULL(full_expr, (int){0}, "%s %c (%s)", name.value, opchar, expr_rhs_src);
        int expr_out_cap = 256;
        char *expr_out = (char*)malloc(expr_out_cap); if(expr_out) expr_out[0]=0;
        VarType etype = parse_expression_from_string(full_expr, table, &expr_out, &expr_out_cap);
        if (!check_set_type_immutable(table, mangled, etype, set_tok.line, set_tok.col, lexer))
            return;
        symbol_table_update(table, mangled, etype);
        ASTNode *node = create_node(NODE_SET, cname, expr_out);
        node->var_type = etype;
        node->is_expr = 1;
        emit(node);
        return;
    /* set obj.field[.subfield...] = val (object field assignment) */
    } else if (op_tok.type == TOKEN_DOT) {
        Token fname = lexer_next(lexer);
        if (token_is_name(fname)) {
            char *rm = mangle_name_alloc(name.value);
            if (symbol_table_has(table, rm)) {
                const char *ocname = symbol_table_get_cname(table, rm);
                const char *base_cname = ocname ? ocname : rm;
                ObjSchema *osc = obj_lookup(base_cname);
                if (!osc) osc = obj_lookup(rm);
                /* resolve dotted path (supports nested objects) */
                char *cur_base = ltng_strdup(base_cname);
                ObjSchema *cur_sc = osc;
                Token cur_fname = fname;
                char *fv = NULL;
                int _ft = -1;
                int path_ok = 1;
                while (1) {
                    _ft = -1;
                    if (cur_sc) {
                        for (int oi = 0; oi < cur_sc->count; oi++) {
                            if (strcmp(cur_sc->fields[oi].name, cur_fname.value) == 0) { _ft = cur_sc->fields[oi].type; break; }
                        }
                    }
                    free(fv);
                    fv = obj_resolve_field_alloc(cur_base, cur_fname.value);
                    /* drill into nested object when more .field segments follow */
                    if (_ft == TYPE_OBJECT && lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 1 < lexer->count) {
                        Token _nf = lexer->tokens[lexer->current + 1];
                        Token _nf2 = (lexer->current + 2 < lexer->count) ? lexer->tokens[lexer->current + 2] : _nf;
                        if ((token_is_name(_nf)) && _nf2.type != TOKEN_LPAREN) {
                            /* consume .name and continue */
                            lexer_next(lexer); /* . */
                            cur_fname = lexer_next(lexer);
                            ObjSchema *next_sc = obj_lookup(fv);
                            free(cur_base);
                            cur_base = ltng_strdup(fv);
                            cur_sc = next_sc;
                            continue;
                        }
                    }
                    break;
                }
                if (path_ok && _ft == TYPE_ARRAY) {
                    if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                        /* set x.a[i] = val */
                        int ic = 0, icap = 4;
                        char **iexprs = (char**)malloc(icap * sizeof(char*));
                        while (lexer_peek(lexer).type == TOKEN_LBRACKET) {
                            lexer_next(lexer); /* [ */
                            if (ic >= icap) { icap*=2; iexprs=(char**)realloc(iexprs,icap*sizeof(char*)); }
                            iexprs[ic]=(char*)malloc(256); if(iexprs[ic])iexprs[ic][0]=0;
                            { int iexpr_cap256 = 256; collect_expression(lexer,table,&iexprs[ic],&iexpr_cap256,1,0,NULL,NULL,NULL,NULL); }
                            if(lexer_peek(lexer).type==TOKEN_RBRACKET) lexer_next(lexer);
                            ic++;
                        }
                        Token eq = lexer_next(lexer);
                        if (eq.type != TOKEN_EQUALS && eq.type != TOKEN_TO) {
                            error_state_add(parser_errors, eq.line, eq.col, "Expected '=' in set");
                            for(int i=0;i<ic;i++) free(iexprs[i]);
                            free(iexprs); free(fv); free(cur_base); free(rm); return;
                        }
                        char *rhs = (char*)malloc(256); int rhs_cap256 = 256; if(rhs)rhs[0]=0;
                        VarType rtype = collect_expression(lexer,table,&rhs,&rhs_cap256,0,0,NULL,NULL,NULL,NULL);
                        char *ce = (char*)malloc(256); if(ce)ce[0]=0; int cp=0, cc = 256;
                        #define OFAS(...) do{ int _n=snprintf(ce+cp,cc-cp,__VA_ARGS__); if(_n>0){ if(cp+_n>=cc){int nc2=cc*2+_n; char *nb=realloc(ce,nc2); if(nb){ce=nb;cc=nc2;_n=snprintf(ce+cp,cc-cp,__VA_ARGS__);} } cp+=_n; if(cp>cc)cp=cc; } }while(0)
                        OFAS("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ int __idx=(int)(%s); if(__idx>0)__idx--; else if(__idx<0)__idx=__ah->len+__idx; if(__idx>=0){ ", fv, iexprs[0]);
                        if (rtype==TYPE_INT||rtype==TYPE_BOOL) OFAS("char *__v=_ltng_ds_fmt(\"%%lld\",(long long)(%s)); ", rhs);
                        else if (rtype==TYPE_FLOAT || rtype==TYPE_NUM) OFAS("char *__v=_ltng_ds_fmt(\"%%g\",(double)(%s)); ", rhs);
                        else OFAS("char *__v=_ltng_ds_new(%s); ", rhs);
                        OFAS("if(__idx>=__ah->len){ _ltng_arr_ensure(&__ah->d,&__ah->len,&__ah->cap,__idx+1); for(int __j=__ah->len;__j<__idx;__j++){ __ah->d[__j]=_ltng_v_from_cstr_dyn(\"\"); _ltng_arr_retain_v(__ah->d[__j]); } __ah->len=__idx+1; } _ltng_arr_set_elem_s(__ah->d,__idx,__v); free(__v); } } \"\"; })");
                        #undef OFAS
                        ASTNode *sn = create_node(NODE_CALL, "", ce); sn->is_expr=1; emit(sn);
                        for(int i=0;i<ic;i++) free(iexprs[i]);
                        free(iexprs); free(rhs); free(fv); free(cur_base); free(rm);
                        return;
                    } else if (lexer_peek(lexer).type == TOKEN_EQUALS || lexer_peek(lexer).type == TOKEN_TO) {
                        /* set x.a = <array expr> */
                        lexer_next(lexer); /* = / to */
                        char *rhs = (char*)malloc(256); int rhs_cap256 = 256; if(rhs)rhs[0]=0;
                        VarType rtype = collect_expression(lexer,table,&rhs,&rhs_cap256,0,0,NULL,NULL,NULL,NULL);
                        (void)rtype;
                        ASTNode *sn = create_node(NODE_SET, fv, rhs);
                        sn->var_type = TYPE_STRING; sn->is_expr = 1; emit(sn);
                        free(fv); free(cur_base); free(rm);
                        return;
                    }
                } else if (path_ok && _ft != -1) {
                    /* scalar/nested field assignment: only '=' form is supported */
                    if (lexer_peek(lexer).type == TOKEN_EQUALS) {
                        lexer_next(lexer); /* = */
                        char *rhs = (char*)malloc(256); int rhs_cap256 = 256; if(rhs)rhs[0]=0;
                        VarType rtype = collect_expression(lexer,table,&rhs,&rhs_cap256,0,0,NULL,NULL,NULL,NULL);
                        ASTNode *sn = create_node(NODE_SET, fv, rhs);
                        sn->is_expr = 1;
                        /* Object fields are char* ds slots; format by RHS type. */
                        if (rtype == TYPE_INT) sn->var_type = TYPE_INT;
                        else if (rtype == TYPE_FLOAT) sn->var_type = TYPE_FLOAT;
                        else if (rtype == TYPE_NUM) sn->var_type = TYPE_NUM;
                        else if (rtype == TYPE_BOOL) sn->var_type = TYPE_BOOL;
                        else if (rtype == TYPE_STRING || rtype == TYPE_CHAR || rtype == TYPE_NULL) sn->var_type = TYPE_STRING;
                        else if (_ft == TYPE_INT || _ft == TYPE_FLOAT || _ft == TYPE_NUM || _ft == TYPE_BOOL) sn->var_type = _ft;
                        else sn->var_type = TYPE_STRING;
                        emit(sn);
                        free(fv); free(cur_base); free(rm);
                        return;
                    }
                    if (lexer_peek(lexer).type == TOKEN_TO) {
                        error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col,
                            "Use '=' for object field assignment (e.g. set x.a = 5)");
                        skip_to_newline(lexer);
                        free(fv); free(cur_base); free(rm);
                        return;
                    }
                } else if (osc == NULL && lexer_peek(lexer).type == TOKEN_EQUALS) {
                    /* No-schema / untyped-param object dot property set: mutate objh handle at runtime */
                    lexer_next(lexer); /* = */
                    int _rsi = lexer->current;
                    Token _rst = lexer_peek(lexer);
                    char *rhs = (char*)malloc(256); int rhs_cap256 = 256; if(rhs)rhs[0]=0;
                    VarType rtype = collect_expression(lexer,table,&rhs,&rhs_cap256,0,0,NULL,NULL,NULL,NULL);
                    char *_rhs_src = NULL;
                    if (lexer->source && _rst.line > 0 && lexer->current > _rsi) {
                        Token _r_end = lexer->tokens[lexer->current];
                        char *_rs_raw = ltng_src_slice(lexer->source, _rst.line, _rst.col, _r_end.line, _r_end.col);
                        _rhs_src = ltng_trim_ws_dup_stmt(_rs_raw);
                        free(_rs_raw);
                    }
                    ASTNode *sn = create_node(NODE_SET, cur_base, rhs);
                    sn->var_type = (rtype != TYPE_NULL) ? rtype : TYPE_STRING;
                    sn->is_expr = 1;
                    sn->array_index = ltng_strdup(cur_fname.value);
                    if (_rhs_src && ltng_is_bare_ident_src_stmt(_rhs_src)) {
                        char *_rm2 = mangle_name_alloc(_rhs_src);
                        const char *_rcn = symbol_table_get_cname(table, _rm2);
                        if (!_rcn || !_rcn[0]) _rcn = _rm2;
                        char *_uid = ltng_unwrap_num_ident_stmt(sn->value);
                        int _is_same = (sn->value && strcmp(sn->value, _rcn) == 0);
                        if (_uid || _is_same) {
                            free(sn->value);
                            sn->value = ltng_strdup(_rcn);
                            sn->var_type = TYPE_STRING;
                        } else {
                            if (rtype == TYPE_STRING || rtype == TYPE_CHAR || rtype == TYPE_NULL) sn->var_type = TYPE_STRING;
                        }
                        if (_uid) free(_uid);
                        free(_rm2);
                    } else if ((sn->value && (strncmp(sn->value, "_ltng_add_sn(", 13) == 0 || strncmp(sn->value, "_ltng_concat_dyn(", 18) == 0)) || rtype == TYPE_CHAR || rtype == TYPE_NULL) {
                        sn->var_type = TYPE_STRING;
                    }
                    if (_rhs_src && _rhs_src[0]) sn->rhs_src_expr = ltng_strdup(_rhs_src);
                    emit(sn);
                    free(_rhs_src);
                    free(fv); free(cur_base); free(rm);
                    return;
                } else if (osc == NULL && lexer_peek(lexer).type == TOKEN_TO) {
                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col,
                        "Use '=' for object field assignment (e.g. set x.a = 5)");
                    skip_to_newline(lexer);
                    free(fv); free(cur_base); free(rm);
                    return;
                }
                free(fv);
                free(cur_base);
            }
            free(rm);
        }
        /* not an obj.field[i] array set we handle - fall through; restore? We consumed DOT and fname */
        /* For now, error on unsupported set obj.field */
        error_state_add(parser_errors, fname.line, fname.col, "Unsupported object field assignment");
        skip_to_newline(lexer);
        return;
    } else if (op_tok.type != TOKEN_EQUALS) {
        error_state_add(parser_errors, name.line, name.col,
            "Expected '=' after variable name");
        skip_to_newline(lexer);
        return;
    }

    /* Array assignment/copy/slice/literal on existing array variable:
       set a = b, set a = b.copy(), set a = b.slice(s,e), set a = [1,2,3] */
    if (symbol_table_get(table, mangled) == TYPE_ARRAY) {
        if (lexer_peek(lexer).type == TOKEN_LBRACKET) {
            int _al_saved = lexer->current;
            lexer_next(lexer); /* consume [ */
            ASTNode *arr = create_node(NODE_ARRAY_LIT, mangled, "");
            if (!parse_array_literal(lexer, table, arr)) {
                error_state_add(parser_errors, set_tok.line, set_tok.col,
                    "Invalid array literal");
                skip_to_newline(lexer);
                return;
            }
            Token _al_next = lexer_peek(lexer);
            if (_al_next.type == TOKEN_DOT || _al_next.type == TOKEN_LBRACKET) {
                /* Postfix on array literal - parse as general expression */
                free_node_list(arr);
                lexer->current = _al_saved;
                char *_expr = (char*)malloc(256); int _expr_cap256 = 256; if(_expr) _expr[0]=0;
                VarType _etype = collect_expression(lexer, table, &_expr, &_expr_cap256, 0, 0, NULL,NULL,NULL,NULL);
                if (_etype == TYPE_ARRAY) {
                    ASTNode *node = create_node(NODE_SET, cname, _expr);
                    node->var_type = TYPE_ARRAY;
                    node->is_expr = 1;
                    node->array_elem_count = 0;
                    emit(node);
                    return;
                }
                /* scalar result - fall through not easy; emit as set expr */
                ASTNode *node = create_node(NODE_SET, cname, _expr);
                node->var_type = _etype;
                node->is_expr = 1;
                emit(node);
                return;
            }
            if (!check_set_type_immutable(table, mangled, TYPE_ARRAY, set_tok.line, set_tok.col, lexer)) {
                free_node_list(arr);
                return;
            }
            symbol_table_set_array_dims(table, mangled, arr->array_dim_count, arr->array_dims);
            symbol_table_set_array_elem_type(table, mangled, arr->array_elem_type); symbol_table_set_array_allowed_types(table, mangled, arr->array_allowed_types);
            ASTNode *node = create_node(NODE_SET, cname, arr->value);
            node->var_type = TYPE_ARRAY;
            node->array_elem_type = arr->array_elem_type; node->array_allowed_types = arr->array_allowed_types;
            node->array_dim_count = arr->array_dim_count;
            node->array_dims = malloc(arr->array_dim_count * sizeof(int));
            for (int d = 0; d < arr->array_dim_count; d++) node->array_dims[d] = arr->array_dims[d];
            node->array_elem_count = arr->array_elem_count;
            node->is_expr = 0;
            emit(node);
            free_node_list(arr);
            return;
        }
        Token src_tok = lexer_peek(lexer);
        if (src_tok.type == TOKEN_IDENT && !is_type_keyword(src_tok.value) && !is_bool_value(src_tok.value)) {
            char *sm = mangle_name_alloc(src_tok.value);
            if (symbol_table_has(table, sm) && symbol_table_get(table, sm) == TYPE_ARRAY) {
                Token n2 = lexer->tokens[lexer->current + 1];
                if (n2.type == TOKEN_NEWLINE || n2.type == TOKEN_EOF || n2.type == TOKEN_RBRACE) {
                    /* set a = b */
                    lexer_next(lexer); /* consume src ident */
                    const char *scname = symbol_table_get_cname(table, sm);
                    int *sd = NULL; int sdc = 0;
                    if (symbol_table_get_array_dims(table, sm, &sd, &sdc))
                        symbol_table_set_array_dims(table, mangled, sdc, sd);
                    symbol_table_set_array_elem_type(table, mangled, symbol_table_get_array_elem_type(table, sm));
                    /* Alias into existing array variable (dst). */
                    ASTNode *cp = create_node(NODE_ARRAY_COPY, (char *)cname, (char *)scname);
                    cp->is_expr = 1; cp->is_alias = 1;
                    emit(cp);
                    return;
                } else if (n2.type == TOKEN_DOT) {
                    Token n3 = lexer->tokens[lexer->current + 2];
                    if ((n3.type == TOKEN_IDENT || token_is_name(n3)) &&
                        strcmp(n3.value, "copy") == 0) {
                        /* set a = b.copy() */
                        lexer_next(lexer); /* consume src ident */
                        lexer_next(lexer); /* consume . */
                        lexer_next(lexer); /* consume copy */
                        if (lexer_peek(lexer).type != TOKEN_LPAREN) {
                            error_state_add(parser_errors, n3.line, n3.col,
                                "Expected '(' after 'copy'");
                            skip_to_newline(lexer);
                            return;
                        }
                        lexer_next(lexer); /* consume ( */
                        if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                            error_state_add(parser_errors, lexer_peek(lexer).line,
                                lexer_peek(lexer).col, "Expected ')' after 'copy()'");
                            skip_to_newline(lexer);
                            return;
                        }
                        lexer_next(lexer); /* consume ) */
                        const char *scname = symbol_table_get_cname(table, sm);
                        int *sd2 = NULL; int sdc2 = 0;
                        if (symbol_table_get_array_dims(table, sm, &sd2, &sdc2))
                            symbol_table_set_array_dims(table, mangled, sdc2, sd2);
                        symbol_table_set_array_elem_type(table, mangled, symbol_table_get_array_elem_type(table, sm));
                        ASTNode *cp = create_node(NODE_ARRAY_COPY, (char *)cname, (char *)scname);
                        cp->is_expr = 1;
                        emit(cp);
                        /* Support chaining: set b = a.copy().sort() */
                        emit_chained_methods_on_array_var(lexer, table, name.value, mangled);
                        return;
                    } else if ((n3.type == TOKEN_IDENT || token_is_name(n3)) &&
                               strcmp(n3.value, "slice") == 0) {
                        /* set a = b.slice(s, e) */
                        lexer_next(lexer); /* consume src ident */
                        lexer_next(lexer); /* consume . */
                        lexer_next(lexer); /* consume slice */
                        if (lexer_peek(lexer).type != TOKEN_LPAREN) {
                            error_state_add(parser_errors, n3.line, n3.col,
                                "Expected '(' after 'slice'");
                            skip_to_newline(lexer);
                            return;
                        }
                        lexer_next(lexer); /* consume ( */
                        char *start_expr = (char*)malloc(256); int start_expr_cap256 = 256; if(start_expr) start_expr[0]=0;
                        collect_expression(lexer, table, &start_expr, &start_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                        if (lexer_peek(lexer).type != TOKEN_COMMA) {
                            error_state_add(parser_errors, lexer_peek(lexer).line,
                                lexer_peek(lexer).col, "Expected ',' after slice start");
                            skip_to_newline(lexer);
                            return;
                        }
                        lexer_next(lexer); /* consume , */
                        char *end_expr = (char*)malloc(256); int end_expr_cap256 = 256; if(end_expr) end_expr[0]=0;
                        collect_expression(lexer, table, &end_expr, &end_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                        if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                            error_state_add(parser_errors, lexer_peek(lexer).line,
                                lexer_peek(lexer).col, "Expected ')' after slice end");
                            skip_to_newline(lexer);
                            return;
                        }
                        lexer_next(lexer); /* consume ) */
                        const char *scname = symbol_table_get_cname(table, sm);
                        symbol_table_set_array_elem_type(table, mangled, symbol_table_get_array_elem_type(table, sm));
                        char *slrange = (char*)malloc(256); if(slrange) slrange[0]=0;
                        SNPRINTF_FULL(slrange, (int){0}, "%s,%s", start_expr, end_expr);
                        ASTNode *sl = create_node(NODE_ARRAY_SLICE, (char *)cname, (char *)scname);
                        { free(sl->array_index); sl->array_index = ltng_strdup(slrange); }
                        sl->is_expr = 1;
                        emit(sl);
                        /* Support chaining: set b = a.slice(1,3).sort() */
                        emit_chained_methods_on_array_var(lexer, table, name.value, mangled);
                        return;
                    }
                }
            }
        }
    }

    /* set x = make().copy()/slice(...) where x is array and call returns TYPE_ARRAY. */
    {
        Token _ac = lexer_peek(lexer);
        char *_sm2 = mangle_name_alloc(name.value);
        int _tgt_is_arr = symbol_table_has(table, _sm2) && symbol_table_get(table, _sm2) == TYPE_ARRAY;
        free(_sm2);
        if (_tgt_is_arr && (_ac.type == TOKEN_IDENT || token_is_name(_ac)) && is_callable_ident(table, _ac.value) &&
            lexer->current + 1 < lexer->count && lexer->tokens[lexer->current + 1].type == TOKEN_LPAREN) {
            char *_ac_fm = NULL;
            if (!is_function_name_scoped(table, _ac.value) &&
                symbol_table_get_func_ref(table, _ac.value, &_ac_fm, &(int){0})) {
            } else {
                char *_rn = resolve_func_name(table, _ac.value);
                _ac_fm = _rn ? _rn : mangle_name_alloc(_ac.value);
            }
            VarType _ac_rt = infer_function_return_type(_ac_fm ? _ac_fm : "");
            if (_ac_rt == TYPE_ARRAY) {
                int _ac_saved = lexer->current;
                lexer_next(lexer); lexer_next(lexer);
                ASTNode *_ac_call = parse_call_node(lexer, table, _ac.value, _ac.line, _ac.col, NULL);
                char *_ac_cexpr = (char*)malloc(256); int _ac_cexpr_cap256 = 256; if(_ac_cexpr) _ac_cexpr[0]=0;
                build_call_cexpr(_ac_call, &_ac_cexpr, &_ac_cexpr_cap256, table);
                Token _ac_dot = lexer_peek(lexer);
                if (_ac_dot.type == TOKEN_DOT) {
                    int _ac_sd = lexer->current;
                    lexer_next(lexer);
                    Token _ac_mn = lexer_next(lexer);
                    if ((token_is_name(_ac_mn)) && (strcmp(_ac_mn.value,"copy")==0 || strcmp(_ac_mn.value,"slice")==0) &&
                        lexer_peek(lexer).type == TOKEN_LPAREN) {
                        lexer_next(lexer);
                        char *_ac_se=NULL,*_ac_ee=NULL;
                        if (strcmp(_ac_mn.value,"slice")==0) {
                            _ac_se=(char*)malloc(256); int _ac_se_cap256 = 256; if(_ac_se)_ac_se[0]=0;
                            collect_expression(lexer,table,&_ac_se,&_ac_se_cap256,1,1,NULL,NULL,NULL,NULL);
                            if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                            _ac_ee=(char*)malloc(256); int _ac_ee_cap256 = 256; if(_ac_ee)_ac_ee[0]=0;
                            collect_expression(lexer,table,&_ac_ee,&_ac_ee_cap256,1,0,NULL,NULL,NULL,NULL);
                        }
                        if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                        Token _ac_end = lexer_peek(lexer);
                        if (_ac_end.type == TOKEN_NEWLINE || _ac_end.type == TOKEN_EOF || _ac_end.type == TOKEN_RBRACE) {
                            static int _ac_id=0; _ac_id++;
                            char *_ac_tmpn = _ltng_cfmt("__ac_set%d", _ac_id);
                            char *_ac_tmpm = mangle_name_alloc(_ac_tmpn); free(_ac_tmpn);
                            symbol_table_add(table, _ac_tmpm, TYPE_ARRAY);
                            VarType _ac_et = TYPE_NULL; int _ac_et_allowed = 0;
                            if (infer_function_array_elem_type(_ac_fm, &_ac_et, &_ac_et_allowed))
                                symbol_table_set_array_elem_type(table, _ac_tmpm, _ac_et);
                            else
                                symbol_table_set_array_elem_type(table, _ac_tmpm, TYPE_NULL);
                            if (_ac_et_allowed) symbol_table_set_array_allowed_types(table, _ac_tmpm, _ac_et_allowed);
                            const char *_ac_tc = symbol_table_get_cname(table, _ac_tmpm);
                            ASTNode *_ac_let = create_node(NODE_LET, _ac_tc, _ac_cexpr);
                            _ac_let->var_type = TYPE_ARRAY; _ac_let->is_expr = 1; _ac_let->array_elem_count = 0;
                            emit(_ac_let);
                            symbol_table_set_array_elem_type(table, mangled, _ac_et);
                            if (_ac_et_allowed) symbol_table_set_array_allowed_types(table, mangled, _ac_et_allowed);
                            ASTNode *_ac_cp = create_node(strcmp(_ac_mn.value,"copy")==0?NODE_ARRAY_COPY:NODE_ARRAY_SLICE, (char*)cname, (char*)_ac_tc);
                            if (strcmp(_ac_mn.value,"slice")==0) { char *_idx2=_ltng_cfmt("%s,%s",_ac_se?_ac_se:"0",_ac_ee?_ac_ee:"0"); free(_ac_cp->array_index); _ac_cp->array_index=_idx2?_idx2:ltng_strdup("0,0"); }
                            _ac_cp->var_type=TYPE_ARRAY; _ac_cp->array_elem_type=_ac_et; _ac_cp->is_expr=1;
                            emit(_ac_cp);
                            free(_ac_se); free(_ac_ee); free(_ac_cexpr); free(_ac_fm);
                            return;
                        }
                        free(_ac_se); free(_ac_ee);
                    }
                    lexer->current = _ac_sd;
                }
                free(_ac_cexpr);
                lexer->current = _ac_saved;
            }
            free(_ac_fm);
        }
    }

    Token next = lexer_peek(lexer);
    VarType vtype;
    Token value;

    /* anonymous function expression: set f = function(params) { ... } */
    if (next.type == TOKEN_FUNCTION) {
        Token after_fn = lexer->tokens[lexer->current + 1];
        if (after_fn.type == TOKEN_LPAREN) {
            ASTNode *fn = parse_function(lexer, table, g_enclosing_cname);
            if (fn && g_program_ref) {
                fn->next = g_program_ref->functions;
                g_program_ref->functions = fn;
            }
            if (!check_set_type_immutable(table, mangled, TYPE_STRING, set_tok.line, set_tok.col, lexer))
                return;
            symbol_table_update(table, mangled, TYPE_STRING);
            if (fn) {
                int pc = 0;
                for (ASTNode *p = fn->params; p; p = p->next) pc++;
                symbol_table_set_func_ref(table, mangled, fn->name, pc);
            } else {
                symbol_table_set_func_ref(table, mangled, "", -1);
            }
            char *fval = (char*)malloc(256); if(fval) fval[0]=0;
            if (fn && fn->capture_count > 0) {
                char *expr = (char*)malloc(256); if(expr) expr[0]=0;
                SNPRINTF_FULL(expr, (int){0}, "\"%s\"", fn->name);
                for (int ci = 0; ci < fn->capture_count; ci++) {
                    char *tmp = (char*)malloc(256); if(tmp) tmp[0]=0;
                    SNPRINTF_FULL(tmp, (int){0}, "_ltng_add_sn(_ltng_add_sn(%s,\"\\001\"),_ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s)))", expr, fn->captures[ci]);
                    SNPRINTF_FULL(expr, (int){0}, "%s", tmp);
                }
                SNPRINTF_FULL(fval, (int){0}, "%s", expr);
            } else {
                SNPRINTF_FULL(fval, (int){0}, "\"%s\"", fn ? fn->name : "");
            }
            ASTNode *node = create_node(NODE_SET, cname, fval);
            node->var_type = TYPE_STRING;
            node->is_expr = 1;
            emit(node);
            return;
        }
    }

    /* named function reference: set f = someFunc */
    if (next.type == TOKEN_IDENT) {
        Token after_fnref = (lexer->current + 1 < lexer->count) ? lexer->tokens[lexer->current + 1] : next;
        if (after_fnref.type == TOKEN_NEWLINE || after_fnref.type == TOKEN_EOF ||
            after_fnref.type == TOKEN_RBRACE) {
            char *mangled_ref = mangle_name_alloc(next.value);
            int is_var = symbol_table_has(table, mangled_ref) || symbol_table_has(table, next.value);
            char *ref_cname = NULL; int ref_pc = -1;
            if (!is_var && resolve_func_ref_info(table, next.value, &ref_cname, &ref_pc)) {
                lexer_next(lexer);
                if (!check_set_type_immutable(table, mangled, TYPE_STRING, set_tok.line, set_tok.col, lexer))
                    return;
                symbol_table_update(table, mangled, TYPE_STRING);
                symbol_table_set_func_ref(table, mangled, ref_cname, ref_pc);
                ASTNode *_rfn = find_function_ast_by_name(ref_cname);
                char *fval = (char*)malloc(256); if(fval) fval[0]=0;
                if (_rfn && _rfn->capture_count > 0) {
                    SNPRINTF_FULL(fval, (int){0}, "\"%s\"", ref_cname);
                    for (int _ci = 0; _ci < _rfn->capture_count; _ci++) {
                        char *_old = fval;
                        fval = _ltng_cfmt("_ltng_add_sn(_ltng_add_sn(%s,\"\\001\"),_ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s)))", _old ? _old : "\"\"", _rfn->captures[_ci]);
                        free(_old);
                    }
                } else {
                    SNPRINTF_FULL(fval, (int){0}, "\"%s\"", ref_cname);
                }
                ASTNode *node = create_node(NODE_SET, cname, fval);
                node->var_type = TYPE_STRING;
                node->is_expr = 1;
                emit(node);
                return;
            }
        }
    }

    /* object literal assignment */
    if (next.type == TOKEN_LBRACE) {
        lexer_next(lexer); /* consume { */
        if (!check_set_type_immutable(table, mangled, TYPE_OBJECT, set_tok.line, set_tok.col, lexer))
            return;
        parse_object_literal(lexer, table, mangled, 0, 1);
        return;
    }

    Token next2 = lexer->tokens[lexer->current + 1];
    int is_type_conv_call = (next.type == TOKEN_IDENT && is_type_conversion(next.value) &&
                             next2.type == TOKEN_LPAREN);

    if (next.type == TOKEN_IDENT && is_type_keyword(next.value) && !is_type_conv_call) {
        Token type_tok = lexer_next(lexer);
        vtype = type_keyword_to_vartype(type_tok.value);

        Token peek_val = lexer_peek(lexer);
        if (peek_val.type == TOKEN_NEWLINE || peek_val.type == TOKEN_EOF) {
            error_state_add(parser_errors, type_tok.line, type_tok.col,
                "Expected value after type");
            skip_to_newline(lexer);
            return;
        }

        Token peek_val2 = lexer_peek(lexer);
        {
            char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
            /* Skip try_parse_sole_call_expr for array.push/pop */
            if (!(lexer->current + 2 < lexer->count &&
                  lexer->tokens[lexer->current + 1].type == TOKEN_DOT &&
                  lexer->tokens[lexer->current + 2].type == TOKEN_IDENT &&
                  (strcmp(lexer->tokens[lexer->current + 2].value, "push") == 0 ||
                   strcmp(lexer->tokens[lexer->current + 2].value, "pop") == 0))) {
                VarType call_type = TYPE_STRING;
                char *call_cname = NULL;
                if (try_parse_sole_call_expr(lexer, table, &expr, &expr_cap256, 1, &call_type, &call_cname)) {
                    VarType store_type = (call_type == TYPE_VOID) ? TYPE_STRING : call_type;
                    ObjSchema *ret_sc = NULL;
                    if (store_type == TYPE_OBJECT && call_cname[0]) {
                        FuncInfo *cfi = find_funcinfo_by_cname(call_cname);
                        if (!cfi) {
                            for (int i = 0; i < g_func_count; i++) {
                                if (strcmp(g_funcs[i].src, call_cname) == 0 || strcmp(g_funcs[i].name, call_cname) == 0) { cfi = &g_funcs[i]; break; }
                            }
                        }
                        if (cfi && cfi->return_obj_base[0]) ret_sc = obj_lookup(cfi->return_obj_base);
                        if (!ret_sc) {
                            ASTNode *cfn = find_function_node_by_cname(call_cname);
                            if (cfn && cfn->return_obj_base[0]) ret_sc = obj_lookup(cfn->return_obj_base);
                        }
                    }
                    if (ret_sc) {
                        const char *dcname = symbol_table_get_cname(table, mangled);
                        if (!check_set_type_immutable(table, mangled, TYPE_OBJECT, type_tok.line, type_tok.col, lexer)) return;
                        symbol_table_update(table, mangled, TYPE_OBJECT);
                        
                        ObjSchema ds; objschema_deep_copy(&ds, ret_sc);
                        free(ds.var); ds.var = ltng_strdup(dcname);
                        obj_build_all(&ds);
                        obj_register(dcname, &ds);
                        objschema_free(&ds);
                        ASTNode *node = create_node(NODE_SET, dcname, expr);
                        node->var_type = TYPE_OBJECT;
                        node->is_expr = 1;
                        node->is_default = 1;
                        emit(node);
                        for (int i = 0; i < ret_sc->count; i++) {
                            char *df = obj_resolve_field_alloc(dcname, ret_sc->fields[i].name);
                            char *stage_base = _ltng_cfmt("__ltng_oret_%s", call_cname);
                            char *sf = obj_resolve_field_alloc(stage_base, ret_sc->fields[i].name);
                            ASTNode *sn = create_node(NODE_SET, df ? df : "", sf ? sf : "");
                            sn->var_type = TYPE_STRING;
                            sn->is_expr = 1;
                            sn->is_variable = 1;
                            emit(sn);
                            free(df); free(stage_base); free(sf);
                        }
                        return;
                    }
                    vtype = (call_type == TYPE_VOID) ? TYPE_STRING : call_type;
                    if (!check_set_type_immutable(table, mangled, vtype, type_tok.line, type_tok.col, lexer))
                        return;
                    symbol_table_update(table, mangled, vtype);
                    ASTNode *node = create_node(NODE_SET, cname, expr);
                    node->var_type = vtype;
                    node->is_expr = 1;
                    node->is_default = 1; /* sole call result */
                    emit(node);
                    return;
                }
            }
        }
        if (has_operator_ahead(lexer) || peek_val2.type == TOKEN_MINUS ||
            peek_val2.type == TOKEN_BANG || peek_val2.type == TOKEN_LPAREN) {
            Token _st = lexer_peek(lexer);
            char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
            VarType expr_type = collect_expression(lexer, table, &expr, &expr_cap256, 0, 0, NULL, NULL, NULL, NULL);
            Token _etok = lexer_peek(lexer);
            vtype = expr_type;
            if (!check_set_type_immutable(table, mangled, vtype, type_tok.line, type_tok.col, lexer))
                return;
            symbol_table_update(table, mangled, vtype);
            ASTNode *node = create_node(NODE_SET, cname, expr);
            node->var_type = vtype;
            node->is_expr = 1;
            { char *_sx=ltng_src_slice(lexer->source,_st.line,_st.col,_etok.line,_etok.col); if(_sx){ node->src_expr=_sx; } }
            emit(node);
            return;
        }

        Token typeof_val = {0};
        if (try_parse_typeof(lexer, table, &typeof_val)) {
            if (typeof_val.type == TOKEN_STRING && typeof_val.value && strncmp(typeof_val.value, "\1RT:", 4) == 0) {
                ASTNode *_tn = create_node(NODE_SET, cname, typeof_val.value + 4);
                _tn->var_type = TYPE_STRING; _tn->is_expr = 1; emit(_tn); return;
            }
            value = typeof_val;
        } else {
            value = lexer_next(lexer);
        }

        if (vtype == TYPE_INT && value.type != TOKEN_INT_LIT) {
            error_state_add(parser_errors, value.line, value.col,
                "Expected integer value for 'int' type");
            skip_to_newline(lexer);
            return;
        }
        if (vtype == TYPE_STRING && value.type != TOKEN_STRING) {
            error_state_add(parser_errors, value.line, value.col,
                "Expected string value for 'string' type");
            skip_to_newline(lexer);
            return;
        }
        if (vtype == TYPE_BOOL && !is_bool_value(value.value) && value.type != TOKEN_STRING) {
            error_state_add(parser_errors, value.line, value.col,
                "Expected bool value (true/t/false/f) for 'bool' type");
            skip_to_newline(lexer);
            return;
        }
    } else if (is_type_conv_call) {
        /* Type conversion call: set x = int("3.14") */
        int sole_conv = 0;
        {
            int i = lexer->current + 2; /* after conv and '(' */
            int depth = 1;
            while (i < lexer->count && depth > 0) {
                TokenType tt = lexer->tokens[i].type;
                if (tt == TOKEN_LPAREN) depth++;
                else if (tt == TOKEN_RPAREN) { depth--; if (depth == 0) { i++; break; } }
                else if (tt == TOKEN_NEWLINE || tt == TOKEN_EOF) { depth = -1; break; }
                i++;
            }
            if (depth == 0) {
                /* end-of-statement after conversion call means sole RHS */
                if (i >= lexer->count) sole_conv = 1;
                else {
                    TokenType tt = lexer->tokens[i].type;
                    if (tt == TOKEN_NEWLINE || tt == TOKEN_EOF || tt == TOKEN_RBRACE) sole_conv = 1;
                }
            }
        }
        if (sole_conv) {
            Token conv = lexer_next(lexer);
            lexer_next(lexer); /* ( */
            /* Collect full argument for complex cases */
            int inner_raw_cap = 256;
            char *inner_raw = (char*)calloc(1,inner_raw_cap);
            int irpos = 0, depth = 1;
            int arg_start = lexer->current;
            while (lexer->current < lexer->count && depth > 0) {
                Token itok = lexer_peek(lexer);
                if (itok.type == TOKEN_LPAREN) depth++;
                else if (itok.type == TOKEN_RPAREN) { depth--; if (depth == 0) break; }
                else if (itok.type == TOKEN_NEWLINE || itok.type == TOKEN_EOF) break;
                itok = lexer_next(lexer);
                token_append_source(&inner_raw, &irpos, &inner_raw_cap, itok);
            }
            while (irpos > 0 && (inner_raw[irpos-1] == ' ' || inner_raw[irpos-1] == '\t')) irpos--;
            inner_raw[irpos] = '\0';
            int arg_end = lexer->current;
            if (lexer->current < lexer->count && lexer_peek(lexer).type == TOKEN_RPAREN) {
                lexer_next(lexer); /* consume ) */
            }
            Token arg = lexer->tokens[arg_start];
            int arg_tok_count = arg_end - arg_start;
            char *expr = (char*)malloc(256); if(expr) SNPRINTF_FULL(expr, (int){0}, "%s", "0");
            VarType expr_type = TYPE_STRING;
            int handled = 0;
            if (arg_tok_count == 1 && (arg.type == TOKEN_STRING || arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT ||
                 arg.type == TOKEN_CHAR || arg.type == TOKEN_IDENT)) {
                handled = 1;
                if (arg.type == TOKEN_STRING && strstr(arg.value, "{(") != NULL) handled = 0;
                if (handled) {
                if (arg.type == TOKEN_STRING && (strcmp(conv.value, "toint") == 0 || strcmp(conv.value, "int") == 0 || strcmp(conv.value, "tofloat") == 0 || strcmp(conv.value, "float") == 0 || strcmp(conv.value, "tonum") == 0 || strcmp(conv.value, "num") == 0)) {
                    const char *sv = arg.value; int slen = (int)strlen(sv), ok = 0;
                    if (slen > 0) { int k=0; if(sv[k]=='+'||sv[k]=='-') k++; int digits=0,dot=0,valid=1; for(;k<slen;k++){ if(sv[k]>='0'&&sv[k]<='9') digits=1; else if(sv[k]=='.'&&!dot) dot=1; else {valid=0;break;} } if(valid&&digits) ok=1; }
                    if (!ok) { char *msg = _ltng_cfmt("Invalid conversion: cannot convert \"%s\" with %s", sv, conv.value); error_state_add(parser_errors, conv.line, conv.col, msg ? msg : ""); free(msg); }
                }
                if (strcmp(conv.value, "toint") == 0 || strcmp(conv.value, "int") == 0) {
                    expr_type = TYPE_INT;
                    if (arg.type == TOKEN_STRING) SNPRINTF_FULL(expr, (int){0}, "(long long)atoll(\"%s\")", arg.value);
                    else if (arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT) SNPRINTF_FULL(expr, (int){0}, "%lld", (long long)atoll(arg.value));
                    else if (arg.type == TOKEN_CHAR) SNPRINTF_FULL(expr, (int){0}, "%lld", (long long)(unsigned char)arg.value[0]);
                    else if (arg.type == TOKEN_IDENT && is_bool_value(arg.value)) SNPRINTF_FULL(expr, (int){0}, "%d", (strcmp(arg.value,"true")==0||strcmp(arg.value,"t")==0)?1:0);
                    else { char *m = mangle_name_alloc(arg.value); if(symbol_table_has(table,m)) SNPRINTF_FULL(expr, (int){0},"(long long)atoll(%s)", symbol_table_get_cname(table,m)); else SNPRINTF_FULL(expr, (int){0},"0"); }
                } else if (strcmp(conv.value, "tofloat") == 0 || strcmp(conv.value, "float") == 0) {
                    expr_type = TYPE_FLOAT;
                    if (arg.type == TOKEN_STRING) SNPRINTF_FULL(expr, (int){0}, "(double)atof(\"%s\")", arg.value);
                    else if (arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT) SNPRINTF_FULL(expr, (int){0}, "%.17g", atof(arg.value));
                    else if (arg.type == TOKEN_IDENT && is_bool_value(arg.value)) SNPRINTF_FULL(expr, (int){0}, "%d.0", (strcmp(arg.value,"true")==0||strcmp(arg.value,"t")==0)?1:0);
                    else { char *m = mangle_name_alloc(arg.value); if(symbol_table_has(table,m)) SNPRINTF_FULL(expr, (int){0},"(double)atof(%s)", symbol_table_get_cname(table,m)); else SNPRINTF_FULL(expr, (int){0},"0.0"); }
                } else if (strcmp(conv.value, "tonum") == 0 || strcmp(conv.value, "num") == 0) {
                    expr_type = TYPE_NUM;
                    if (arg.type == TOKEN_STRING) SNPRINTF_FULL(expr, (int){0}, "(double)atof(\"%s\")", arg.value);
                    else if (arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT) SNPRINTF_FULL(expr, (int){0}, "%.17g", atof(arg.value));
                    else if (arg.type == TOKEN_IDENT && is_bool_value(arg.value)) SNPRINTF_FULL(expr, (int){0}, "%d.0", (strcmp(arg.value,"true")==0||strcmp(arg.value,"t")==0)?1:0);
                    else { char *m = mangle_name_alloc(arg.value); if(symbol_table_has(table,m)) SNPRINTF_FULL(expr, (int){0},"(double)atof(%s)", symbol_table_get_cname(table,m)); else SNPRINTF_FULL(expr, (int){0},"0.0"); }
                } else if (strcmp(conv.value, "tobool") == 0 || strcmp(conv.value, "bool") == 0) {
                    if (arg.type == TOKEN_IDENT && !is_bool_value(arg.value)) {
                        handled = 0;
                    } else {
                        expr_type = TYPE_BOOL;
                        if (arg.type == TOKEN_STRING) {
                            int is_false = (arg.value[0]=='\0' || strcmp(arg.value,"0")==0 || strcmp(arg.value,"false")==0 || strcmp(arg.value,"f")==0);
                            SNPRINTF_FULL(expr, (int){0},"%s", is_false?"false":"true");
                        } else if (arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT) {
                            SNPRINTF_FULL(expr, (int){0},"%s", (atof(arg.value)!=0.0)?"true":"false");
                        } else if (arg.type == TOKEN_IDENT && is_bool_value(arg.value)) {
                            SNPRINTF_FULL(expr, (int){0},"%s", (strcmp(arg.value,"true")==0||strcmp(arg.value,"t")==0)?"true":"false");
                        } else {
                            SNPRINTF_FULL(expr, (int){0},"false");
                        }
                    }
                } else if (strcmp(conv.value, "tostring") == 0 || strcmp(conv.value, "string") == 0) {
                    expr_type = TYPE_STRING;
                    if (arg.type == TOKEN_STRING || arg.type == TOKEN_CHAR) {
                        int p = 0;
                        expr[p++] = '"';
                        for (const char *sp = arg.value; *sp && p < (int)65533; sp++) {
                            unsigned char c = (unsigned char)*sp;
                            if (c=='\\') { expr[p++]='\\'; expr[p++]='\\'; }
                            else if (c=='"') { expr[p++]='\\'; expr[p++]='"'; }
                            else if (c=='\n') { expr[p++]='\\'; expr[p++]='n'; }
                            else if (c=='\t') { expr[p++]='\\'; expr[p++]='t'; }
                            else if (c=='\r') { expr[p++]='\\'; expr[p++]='r'; }
                            else expr[p++] = c;
                        }
                        expr[p++] = '"'; expr[p] = '\0';
                    } else if (arg.type == TOKEN_INT_LIT || arg.type == TOKEN_FLOAT_LIT) SNPRINTF_FULL(expr, (int){0},"\"%s\"", arg.value);
                    else if (arg.type == TOKEN_IDENT && is_bool_value(arg.value)) SNPRINTF_FULL(expr, (int){0},"\"%s\"", (strcmp(arg.value,"true")==0||strcmp(arg.value,"t")==0)?"true":"false");
                    else { char *m = mangle_name_alloc(arg.value); if(symbol_table_has(table,m)) SNPRINTF_FULL(expr, (int){0},"%s", symbol_table_get_cname(table,m)); else SNPRINTF_FULL(expr, (int){0},"\"\""); }
                } else { /* tochar/char */
                    expr_type = TYPE_CHAR;
                    if (arg.type == TOKEN_STRING) {
                        unsigned char ch = (unsigned char)(arg.value[0]?arg.value[0]:0);
                        if (arg.value[0]=='\\' && arg.value[1]) SNPRINTF_FULL(expr, (int){0},"\"\\%c\"", arg.value[1]);
                        else if (ch=='\n') SNPRINTF_FULL(expr, (int){0},"\"\\n\"");
                        else if (ch=='\t') SNPRINTF_FULL(expr, (int){0},"\"\\t\"");
                        else if (ch=='\r') SNPRINTF_FULL(expr, (int){0},"\"\\r\"");
                        else if (ch=='\\') SNPRINTF_FULL(expr, (int){0},"\"\\\\\"");
                        else if (ch=='\"') SNPRINTF_FULL(expr, (int){0},"\"\\\"\"");
                        else SNPRINTF_FULL(expr, (int){0},"\"%c\"", ch);
                    } else if (arg.type == TOKEN_INT_LIT) {
                        int iv = (int)atoi(arg.value);
                        if (iv=='\n') SNPRINTF_FULL(expr, (int){0},"\"\\n\"");
                        else if (iv=='\t') SNPRINTF_FULL(expr, (int){0},"\"\\t\"");
                        else if (iv=='\r') SNPRINTF_FULL(expr, (int){0},"\"\\r\"");
                        else if (iv=='\\') SNPRINTF_FULL(expr, (int){0},"\"\\\\\"");
                        else if (iv=='\"') SNPRINTF_FULL(expr, (int){0},"\"\\\"\"");
                        else if (iv>=32 && iv<=126) SNPRINTF_FULL(expr, (int){0},"\"%c\"", (char)iv);
                        else SNPRINTF_FULL(expr, (int){0}, "({ char *_tc=_ltng_ds_new(\"\"); int _cv=%d; if(_cv=='\\n') _ltng_ds_set(&_tc,\"\\n\"); else if(_cv=='\\t') _ltng_ds_set(&_tc,\"\\t\"); else if(_cv=='\\r') _ltng_ds_set(&_tc,\"\\r\"); else if(_cv=='\\\\') _ltng_ds_set(&_tc,\"\\\\\"); else if(_cv=='\\\"') _ltng_ds_set(&_tc,\"\\\"\"); else _ltng_ds_setfmt(&_tc,\"%%c\",(char)_cv); char *_r=_ltng_as(_tc); free(_tc); _r; })", iv);
                    } else if (arg.type == TOKEN_CHAR) {
                        /* token value for char literal is the char content (possibly escaped like n or \\) */
                        if (arg.value[0]=='\\' && arg.value[1]) SNPRINTF_FULL(expr, (int){0},"\"\\%c\"", arg.value[1]);
                        else if (arg.value[0]=='\n') SNPRINTF_FULL(expr, (int){0},"\"\\n\"");
                        else if (arg.value[0]=='\t') SNPRINTF_FULL(expr, (int){0},"\"\\t\"");
                        else if (arg.value[0]=='\r') SNPRINTF_FULL(expr, (int){0},"\"\\r\"");
                        else if (arg.value[0]=='\\') SNPRINTF_FULL(expr, (int){0},"\"\\\\\"");
                        else if (arg.value[0]=='\"') SNPRINTF_FULL(expr, (int){0},"\"\\\"\"");
                        else SNPRINTF_FULL(expr, (int){0},"\"%c\"", arg.value[0]?arg.value[0]:'\0');
                    } else { char *m = mangle_name_alloc(arg.value); if(symbol_table_has(table,m)) { const char *cn=symbol_table_get_cname(table,m); SNPRINTF_FULL(expr, (int){0},"(_ltng_is_num_str(%s)?((char[]){(char)atoll(%s),0}):((char[]){(%s)[0]? (%s)[0]:0,0}))",cn,cn,cn,cn);} else SNPRINTF_FULL(expr, (int){0},"\"\""); }
                }
            }
            }
            if (!handled) {
                char *conv_expr_src = (char*)malloc(256); if(conv_expr_src) conv_expr_src[0]=0;
                SNPRINTF_FULL(conv_expr_src, (int){0}, "%s(%s)", conv.value, inner_raw);
                int compiled_cap = 256;
                char *compiled = (char*)malloc(compiled_cap); if(compiled) compiled[0]=0; compiled[0] = '\0';
                VarType ctype = parse_expression_from_string(conv_expr_src, table, &compiled, &compiled_cap);
                if (compiled[0] == '\0') SNPRINTF_FULL(compiled, (int){0}, "0");
                if (strcmp(conv.value, "toint") == 0 || strcmp(conv.value, "int") == 0) {
                    expr_type = TYPE_INT;
                    if (ctype == TYPE_INT || ctype == TYPE_BOOL) SNPRINTF_FULL(expr, (int){0},"(long long)(%s)", compiled);
                    else SNPRINTF_FULL(expr, (int){0},"(long long)atoll(%s)", compiled);
                } else if (strcmp(conv.value, "tofloat") == 0 || strcmp(conv.value, "float") == 0) {
                    expr_type = TYPE_FLOAT;
                    if (ctype == TYPE_FLOAT || ctype == TYPE_NUM) SNPRINTF_FULL(expr, (int){0},"(double)(%s)", compiled);
                    else if (ctype == TYPE_INT || ctype == TYPE_BOOL) SNPRINTF_FULL(expr, (int){0},"(double)(%s)", compiled);
                    else SNPRINTF_FULL(expr, (int){0},"(double)atof(%s)", compiled);
                } else if (strcmp(conv.value, "tonum") == 0 || strcmp(conv.value, "num") == 0) {
                    expr_type = TYPE_NUM;
                    if (ctype == TYPE_FLOAT || ctype == TYPE_NUM) SNPRINTF_FULL(expr, (int){0},"(double)(%s)", compiled);
                    else if (ctype == TYPE_INT || ctype == TYPE_BOOL) SNPRINTF_FULL(expr, (int){0},"(double)(%s)", compiled);
                    else SNPRINTF_FULL(expr, (int){0},"(double)atof(%s)", compiled);
                } else if (strcmp(conv.value, "tobool") == 0 || strcmp(conv.value, "bool") == 0) {
                    expr_type = TYPE_BOOL;
                    if (ctype == TYPE_BOOL) SNPRINTF_FULL(expr, (int){0},"%s", compiled);
                    else SNPRINTF_FULL(expr, (int){0},"(((%s)[0]!='\\0'&&strcmp(%s,\"0\")!=0&&strcmp(%s,\"false\")!=0&&strcmp(%s,\"f\")!=0)?\"true\":\"false\")", compiled, compiled, compiled, compiled);
                } else if (strcmp(conv.value, "tochar") == 0 || strcmp(conv.value, "char") == 0) {
                    expr_type = TYPE_CHAR;
                    SNPRINTF_FULL(expr, (int){0},"%s", compiled);
                } else {
                    expr_type = TYPE_STRING;
                    SNPRINTF_FULL(expr, (int){0},"%s", compiled);
                }
            }
            VarType _set_vt = expr_type;
            if (strcmp(conv.value,"tobool")==0||strcmp(conv.value,"bool")==0) _set_vt = TYPE_BOOL;
            if (strcmp(conv.value,"tochar")==0||strcmp(conv.value,"char")==0) _set_vt = TYPE_CHAR;
            if (!check_set_type_immutable(table, mangled, _set_vt, set_tok.line, set_tok.col, lexer))
                return;
            symbol_table_update(table, mangled, _set_vt);
            ASTNode *node = create_node(NODE_SET, cname, expr);
            node->var_type = _set_vt;
            if (node->var_type == TYPE_INT || node->var_type == TYPE_FLOAT || node->var_type == TYPE_NUM) node->is_expr = 1;
            else if (node->var_type == TYPE_BOOL) {
                node->is_expr = 0;
                if (strchr(expr, '(') != NULL || strncmp(expr, "_ltng", 5) == 0) node->is_expr = 1;
            } else {
                node->is_expr = 1;
            }
            emit(node);
            return;
        }
        char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
        VarType expr_type = collect_expression(lexer, table, &expr, &expr_cap256, 0, 0, NULL, NULL, NULL, NULL);
        if (!check_set_type_immutable(table, mangled, expr_type, set_tok.line, set_tok.col, lexer))
            return;
        symbol_table_update(table, mangled, expr_type);
        ASTNode *node = create_node(NODE_SET, cname, expr);
        node->var_type = expr_type;
        node->is_expr = 1;
        emit(node);
        return;
    } else {
        Token peek_first = lexer_peek(lexer);
        int use_expr = has_operator_ahead(lexer) || peek_first.type == TOKEN_LPAREN ||
            peek_first.type == TOKEN_MINUS || peek_first.type == TOKEN_BANG;
        if (!use_expr && peek_first.type == TOKEN_IDENT &&
            !is_bool_value(peek_first.value) && !is_type_keyword(peek_first.value)) {
            int saved = lexer->current;
            lexer_next(lexer);
            Token peek_second = lexer_peek(lexer);
            lexer->current = saved;
            if (peek_second.type == TOKEN_NEWLINE || peek_second.type == TOKEN_EOF || peek_second.type == TOKEN_LPAREN || peek_second.type == TOKEN_DOT) {
                use_expr = 1;
            }
        }
        if (use_expr) {
            char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
            /* Skip try_parse_sole_call_expr for array.push/pop - let
               collect_expression handle them as inline C expressions */
            if (!(lexer->current + 2 < lexer->count &&
                  lexer->tokens[lexer->current + 1].type == TOKEN_DOT &&
                  lexer->tokens[lexer->current + 2].type == TOKEN_IDENT &&
                  (strcmp(lexer->tokens[lexer->current + 2].value, "push") == 0 ||
                   strcmp(lexer->tokens[lexer->current + 2].value, "pop") == 0))) {
                VarType call_type = TYPE_STRING;
                char *call_cname = NULL;
                if (try_parse_sole_call_expr(lexer, table, &expr, &expr_cap256, 1, &call_type, &call_cname)) {
                    VarType store_type = (call_type == TYPE_VOID) ? TYPE_STRING : call_type;
                    ObjSchema *ret_sc = NULL;
                    if (store_type == TYPE_OBJECT && call_cname[0]) {
                        FuncInfo *cfi = find_funcinfo_by_cname(call_cname);
                        if (!cfi) {
                            for (int i = 0; i < g_func_count; i++) {
                                if (strcmp(g_funcs[i].src, call_cname) == 0 || strcmp(g_funcs[i].name, call_cname) == 0) { cfi = &g_funcs[i]; break; }
                            }
                        }
                        if (cfi && cfi->return_obj_base[0]) ret_sc = obj_lookup(cfi->return_obj_base);
                        if (!ret_sc) {
                            ASTNode *cfn = find_function_node_by_cname(call_cname);
                            if (cfn && cfn->return_obj_base[0]) ret_sc = obj_lookup(cfn->return_obj_base);
                        }
                    }
                    if (ret_sc) {
                        const char *dcname = symbol_table_get_cname(table, mangled);
                        if (!check_set_type_immutable(table, mangled, TYPE_OBJECT, set_tok.line, set_tok.col, lexer)) return;
                        symbol_table_update(table, mangled, TYPE_OBJECT);
                        
                        ObjSchema ds; objschema_deep_copy(&ds, ret_sc);
                        free(ds.var); ds.var = ltng_strdup(dcname);
                        obj_build_all(&ds);
                        obj_register(dcname, &ds);
                        objschema_free(&ds);
                        ASTNode *node = create_node(NODE_SET, dcname, expr);
                        node->var_type = TYPE_OBJECT;
                        node->is_expr = 1;
                        node->is_default = 1;
                        emit(node);
                        for (int i = 0; i < ret_sc->count; i++) {
                            char *df = obj_resolve_field_alloc(dcname, ret_sc->fields[i].name);
                            char *stage_base = _ltng_cfmt("__ltng_oret_%s", call_cname);
                            char *sf = obj_resolve_field_alloc(stage_base, ret_sc->fields[i].name);
                            ASTNode *sn = create_node(NODE_SET, df ? df : "", sf ? sf : "");
                            sn->var_type = TYPE_STRING;
                            sn->is_expr = 1;
                            sn->is_variable = 1;
                            emit(sn);
                            free(df); free(stage_base); free(sf);
                        }
                        return;
                    }
                    vtype = (call_type == TYPE_VOID) ? TYPE_STRING : call_type;
                    if (!check_set_type_immutable(table, mangled, vtype, set_tok.line, set_tok.col, lexer))
                        return;
                    {
                        VarType _prev = symbol_table_get(table, mangled);
                        if (vtype == TYPE_ARRAY && _prev != TYPE_ARRAY) {
                            /* All scalars are char* slots in C; promote to TYPE_NULL to hold ah handle */
                            symbol_table_update(table, mangled, TYPE_NULL);
                            ASTNode *node = create_node(NODE_SET, cname, expr);
                            node->var_type = TYPE_NULL;
                            node->is_expr = 1;
                            node->is_default = 1; /* sole call result */
                            emit(node);
                            return;
                        }
                    }
                    if (vtype == TYPE_ARRAY && call_cname && call_cname[0]) {
                        VarType _sec_et = TYPE_NULL; int _sec_allowed = 0;
                        if (infer_function_array_elem_type(call_cname, &_sec_et, &_sec_allowed)) {
                            symbol_table_set_array_elem_type(table, mangled, _sec_et);
                            if (_sec_allowed) symbol_table_set_array_allowed_types(table, mangled, _sec_allowed);
                        }
                    }
                    symbol_table_update(table, mangled, vtype);
                    ASTNode *node = create_node(NODE_SET, cname, expr);
                    node->var_type = vtype;
                    node->is_expr = 1;
                    node->is_default = 1; /* sole call result */
                    emit(node);
                    return;
                }
            }
            int expr_cap256_3 = 256; VarType expr_type = collect_expression(lexer, table, &expr, &expr_cap256_3, 0, 0, NULL, NULL, NULL, NULL);
            vtype = expr_type;
            if (!check_set_type_immutable(table, mangled, vtype, set_tok.line, set_tok.col, lexer))
                return;
            {
                VarType _prev = symbol_table_get(table, mangled);
                if (vtype == TYPE_ARRAY && _prev != TYPE_ARRAY) {
                    /* All scalars are char* slots in C; promote to TYPE_NULL to hold ah handle */
                    symbol_table_update(table, mangled, TYPE_NULL);
                    ASTNode *node = create_node(NODE_SET, cname, expr);
                    node->var_type = TYPE_NULL;
                    node->is_expr = 1;
                    emit(node);
                    return;
                }
            }
            symbol_table_update(table, mangled, vtype);
            ASTNode *node = create_node(NODE_SET, cname, expr);
            node->var_type = vtype;
            node->is_expr = 1;
            emit(node);
            return;
        }
        Token typeof_val = {0};
        if (try_parse_typeof(lexer, table, &typeof_val)) {
            if (typeof_val.type == TOKEN_STRING && typeof_val.value && strncmp(typeof_val.value, "\1RT:", 4) == 0) {
                symbol_table_update(table, mangled, TYPE_STRING);
                ASTNode *_tn = create_node(NODE_SET, cname, typeof_val.value + 4);
                _tn->var_type = TYPE_STRING; _tn->is_expr = 1; emit(_tn); return;
            }
            value = typeof_val;
        } else {
            Token peek_check = lexer_peek(lexer);
            if (peek_check.type == TOKEN_IDENT && strcmp(peek_check.value, "typeof") == 0) {
                skip_to_newline(lexer);
                return;
            }
            value = lexer_next(lexer);
            if (value.type != TOKEN_STRING && value.type != TOKEN_INT_LIT &&
                value.type != TOKEN_FLOAT_LIT && value.type != TOKEN_CHAR &&
                !(value.type == TOKEN_IDENT && is_bool_value(value.value))) {
                error_state_add(parser_errors, value.line, value.col,
                    "Expected value after '='");
                skip_to_newline(lexer);
                return;
            }
        }
        if (value.type == TOKEN_CHAR) {
            vtype = TYPE_STRING;
        } else if (value.type == TOKEN_STRING) {
            vtype = TYPE_STRING;
        } else {
            vtype = detect_type(value.value);
        }
    }

    if (!check_set_type_immutable(table, mangled, vtype, set_tok.line, set_tok.col, lexer))
        return;
    symbol_table_update(table, mangled, vtype);

    resolve_string_interpolation(&value, table, value.line, value.col);

    ASTNode *node = create_node(NODE_SET, cname, value.value);
    node->var_type = vtype;

    emit(node);
}

ASTNode *parse_switch(Lexer *lexer, SymbolTable *table) {
    Token kw = lexer_next(lexer);

    Token lp = lexer_next(lexer);
    if (lp.type != TOKEN_LPAREN) {
        error_state_add(parser_errors, lp.line, lp.col,
            "Expected '(' after switch");
        skip_to_newline(lexer);
        return NULL;
    }

    char *cond = (char*)malloc(256); int cond_cap256 = 256; if(cond) cond[0]=0;
    int csl=0,csc=0,cel=0,cec=0;
    VarType ctype = collect_expression(lexer, table, &cond, &cond_cap256, 1, 0, &csl,&csc,&cel,&cec);

    Token rp = lexer_next(lexer);
    if (rp.type != TOKEN_RPAREN) {
        error_state_add(parser_errors, rp.line, rp.col,
            "Expected ')' after switch condition");
        skip_to_newline(lexer);
        return NULL;
    }

    Token lb = lexer_next(lexer);
    while (lb.type == TOKEN_NEWLINE) lb = lexer_next(lexer);
    if (lb.type != TOKEN_LBRACE) {
        error_state_add(parser_errors, lb.line, lb.col,
            "Expected '{' after switch condition");
        skip_to_newline(lexer);
        return NULL;
    }

    ASTNode *sw = create_node(NODE_SWITCH, "", cond);
    sw->line = kw.line; sw->col = kw.col;
    sw->v_sl=csl; sw->v_sc=csc; sw->v_el=cel; sw->v_ec=cec;
    sw->var_type = ctype;
    sw->is_expr = 1;
    ASTNode *last_case = NULL;

    while (1) {
        Token t = lexer_peek(lexer);
        if (t.type == TOKEN_EOF) {
            error_state_add(parser_errors, t.line, t.col,
                "Expected '}' to close switch");
            break;
        }
        if (t.type == TOKEN_RBRACE) {
            lexer_next(lexer);
            break;
        }
        if (t.type == TOKEN_NEWLINE) {
            lexer_next(lexer);
            continue;
        }

                if (t.type == TOKEN_CASE) {
            lexer_next(lexer);
            char *cexpr = (char*)malloc(256); if(cexpr) cexpr[0]=0;
            int cexpr_cap = 256;
            VarType cvt = collect_expression_ex(lexer, table, &cexpr, &cexpr_cap, 1, 0, NULL, NULL, NULL, NULL, 1);
            Token colon = lexer_next(lexer);
            if (colon.type != TOKEN_COLON) {
                error_state_add(parser_errors, colon.line, colon.col,
                    "Expected ':' after case value");
                skip_to_newline(lexer);
                free(cexpr);
                continue;
            }
            (void)cvt;
            /* Normalize string expressions in case values (e.g. "a"+"b", s*2) */
            if (ctype == TYPE_STRING || strchr(cexpr, '"') != NULL) {
                int _hp=0,_hs=0,_in=0; char _qc=0;
                for (const char *_p = cexpr; *_p; _p++) {
                    if (_in) { if (*_p == '\\' && _p[1]) { _p++; continue; } if (*_p == _qc) _in = 0; continue; }
                    if (*_p == '"' || *_p == '\'') { _in = 1; _qc = *_p; continue; }
                    if (*_p == '+') _hp = 1;
                    if (*_p == '*') _hs = 1;
                }
                if (_hp || _hs) normalize_string_expr(&cexpr, &cexpr_cap, 0, table);
            }
            ASTNode *cnode = create_node(NODE_CASE, "", cexpr);
            cnode->is_default = 0;
            cnode->var_type = ctype;
            free(cexpr);

            Token lb2 = lexer_next(lexer);
            while (lb2.type == TOKEN_NEWLINE) lb2 = lexer_next(lexer);
            if (lb2.type != TOKEN_LBRACE) {
                error_state_add(parser_errors, lb2.line, lb2.col,
                    "Expected '{' after case");
                skip_to_newline(lexer);
                continue;
            }
            cnode->body = parse_block(lexer, table, 1);

            if (last_case) last_case->next = cnode;
            else sw->cases = cnode;
            last_case = cnode;
            continue;
        } else if (t.type == TOKEN_DEFAULT) {
            lexer_next(lexer);
            Token colon = lexer_next(lexer);
            if (colon.type != TOKEN_COLON) {
                error_state_add(parser_errors, colon.line, colon.col,
                    "Expected ':' after default");
                skip_to_newline(lexer);
                continue;
            }

            ASTNode *dnode = create_node(NODE_CASE, "", "");
            dnode->is_default = 1;
            dnode->var_type = ctype;

            Token lb2 = lexer_next(lexer);
            while (lb2.type == TOKEN_NEWLINE) lb2 = lexer_next(lexer);
            if (lb2.type != TOKEN_LBRACE) {
                error_state_add(parser_errors, lb2.line, lb2.col,
                    "Expected '{' after default");
                skip_to_newline(lexer);
                continue;
            }
            dnode->body = parse_block(lexer, table, 1);

            if (last_case) last_case->next = dnode;
            else sw->cases = dnode;
            last_case = dnode;
            continue;
        } else {
            error_state_add(parser_errors, t.line, t.col,
                "Unexpected statement in switch (expected case or default)");
            lexer_next(lexer);
            continue;
        }
    }

    return sw;
}



ASTNode *parse_switch(Lexer *lexer, SymbolTable *table);

ASTNode *parse_if_core(Lexer *lexer, SymbolTable *table);
ASTNode *parse_switch(Lexer *lexer, SymbolTable *table);


void transform_inc_dec_stmt(Lexer *lexer, SymbolTable *table) {
    Token t = lexer_peek(lexer);
    if (t.type == TOKEN_PLUS_PLUS) {
        lexer_next(lexer);
        Token name = lexer_next(lexer);
        if (!token_is_name(name)) { skip_to_newline(lexer); return; }
        /* try to be permissive */
        char *mangled = mangle_name_alloc(name.value);
        if (symbol_table_is_const(table, mangled)) { skip_to_newline(lexer); return; }
        if (!symbol_table_has(table, mangled)) {
            /* add if missing? maybe not - but try to proceed */
        }
        char *full_expr = (char*)malloc(256); if(full_expr) full_expr[0]=0;
        SNPRINTF_FULL(full_expr, (int){0}, "%s + 1", name.value);
        int expr_out_cap = 256;
        char *expr_out = (char*)malloc(expr_out_cap); if(expr_out) expr_out[0]=0;
        VarType etype = parse_expression_from_string(full_expr, table, &expr_out, &expr_out_cap);
        if (!symbol_table_has(table, mangled)) {
            symbol_table_update(table, mangled, etype);
        } else {
            symbol_table_update(table, mangled, etype);
        }
        const char *cname = symbol_table_get_cname(table, mangled);
        ASTNode *node = create_node(NODE_SET, cname, expr_out);
        node->var_type = etype;
        node->is_expr = 1;
        emit(node);
        return;
    } else if (t.type == TOKEN_MINUS_MINUS) {
        lexer_next(lexer);
        Token name = lexer_next(lexer);
        if (!token_is_name(name)) { skip_to_newline(lexer); return; }
        char *mangled = mangle_name_alloc(name.value);
        if (symbol_table_is_const(table, mangled)) { skip_to_newline(lexer); return; }
        char *full_expr = (char*)malloc(256); if(full_expr) full_expr[0]=0;
        SNPRINTF_FULL(full_expr, (int){0}, "%s - 1", name.value);
        int expr_out_cap = 256;
        char *expr_out = (char*)malloc(expr_out_cap); if(expr_out) expr_out[0]=0;
        VarType etype = parse_expression_from_string(full_expr, table, &expr_out, &expr_out_cap);
        if (!symbol_table_has(table, mangled)) {
            symbol_table_update(table, mangled, etype);
        } else {
            symbol_table_update(table, mangled, etype);
        }
        const char *cname = symbol_table_get_cname(table, mangled);
        ASTNode *node = create_node(NODE_SET, cname, expr_out);
        node->var_type = etype;
        node->is_expr = 1;
        emit(node);
        return;
    } else if (t.type == TOKEN_IDENT) {
        int saved = lexer->current;
        lexer_next(lexer);
        Token t2 = lexer_peek(lexer);
        if (t2.type == TOKEN_PLUS_PLUS) {
            Token name = t;
            lexer_next(lexer);
            if (is_ltng_reserved(name.value)) { lexer->current = saved; return; }
            char *mangled = mangle_name_alloc(name.value);
            if (!symbol_table_has(table, mangled) || symbol_table_is_const(table, mangled)) { lexer->current = saved; return; }
            char *full_expr = (char*)malloc(256); if(full_expr) full_expr[0]=0;
            SNPRINTF_FULL(full_expr, (int){0}, "%s + 1", name.value);
            int expr_out_cap = 256;
            char *expr_out = (char*)malloc(expr_out_cap); if(expr_out) expr_out[0]=0;
            VarType etype = parse_expression_from_string(full_expr, table, &expr_out, &expr_out_cap);
            symbol_table_update(table, mangled, etype);
            const char *cname = symbol_table_get_cname(table, mangled);
            ASTNode *node = create_node(NODE_SET, cname, expr_out);
            node->var_type = etype;
            node->is_expr = 1;
            emit(node);
            return;
        } else if (t2.type == TOKEN_MINUS_MINUS) {
            Token name = t;
            lexer_next(lexer);
            if (is_ltng_reserved(name.value)) { lexer->current = saved; return; }
            char *mangled = mangle_name_alloc(name.value);
            if (!symbol_table_has(table, mangled) || symbol_table_is_const(table, mangled)) { lexer->current = saved; return; }
            char *full_expr = (char*)malloc(256); if(full_expr) full_expr[0]=0;
            SNPRINTF_FULL(full_expr, (int){0}, "%s - 1", name.value);
            int expr_out_cap = 256;
            char *expr_out = (char*)malloc(expr_out_cap); if(expr_out) expr_out[0]=0;
            VarType etype = parse_expression_from_string(full_expr, table, &expr_out, &expr_out_cap);
            symbol_table_update(table, mangled, etype);
            const char *cname = symbol_table_get_cname(table, mangled);
            ASTNode *node = create_node(NODE_SET, cname, expr_out);
            node->var_type = etype;
            node->is_expr = 1;
            emit(node);
            return;
        }
        lexer->current = saved;
    }
}

void parse_statement(Lexer *lexer, SymbolTable *table);


ASTNode *parse_while(Lexer *lexer, SymbolTable *table) {
    Token kw = lexer_next(lexer);

    Token lp = lexer_next(lexer);
    if (lp.type != TOKEN_LPAREN) {
        error_state_add(parser_errors, lp.line, lp.col,
            "Expected '(' after while");
        skip_to_newline(lexer);
        return NULL;
    }

    char *cond = (char*)malloc(256); int cond_cap256 = 256; if(cond) cond[0]=0;
    int csl=0,csc=0,cel=0,cec=0;
    cond[0] = '\0';
    VarType ctype = TYPE_INT;
    if (lexer->current + 1 < lexer->count) {
        Token _ct = lexer->tokens[lexer->current];
        Token _nt = lexer->tokens[lexer->current + 1];
        if ((_ct.type == TOKEN_IDENT || token_is_name(_ct)) && _nt.type == TOKEN_RPAREN &&
            !is_bool_value(_ct.value) && strcmp(_ct.value, "typeof") != 0) {
            char *_cm = mangle_name_alloc(_ct.value);
            if (symbol_table_has(table, _cm)) {
                VarType _cvt = symbol_table_get(table, _cm);
                int _dyn = 0;
                if (_cvt == TYPE_NULL || _cvt == TYPE_STRING || _cvt == TYPE_CHAR || _cvt == TYPE_OBJECT) _dyn = 1;
                if (symbol_table_is_param(table, _cm) && !symbol_table_get_locked(table, _cm)) {
                    VarType _pdt = effective_param_default_type(_ct.value, _cvt);
                    if (_pdt == _cvt) _dyn = 1;
                }
                if (_dyn) {
                    lexer_next(lexer);
                    const char *_cn = symbol_table_get_cname(table, _cm);
                    SNPRINTF_FULL(cond, (int){0}, "_ltng_str_truthy(%s)", _cn ? _cn : _cm);
                    ctype = TYPE_STRING;
                }
            }
        }
    }
    if (cond[0] == '\0') {
        ctype = collect_expression(lexer, table, &cond, &cond_cap256, 1, 0, &csl,&csc,&cel,&cec);
        if (ctype == TYPE_STRING || ctype == TYPE_CHAR || ctype == TYPE_OBJECT || ctype == TYPE_NULL) {
            char *_tc = _ltng_cfmt("_ltng_str_truthy(%s)", cond);
            if(_tc){ free(cond); cond = _tc; }
        }
    }

    Token rp = lexer_next(lexer);
    if (rp.type != TOKEN_RPAREN) {
        error_state_add(parser_errors, rp.line, rp.col,
            "Expected ')' after while condition");
        skip_to_newline(lexer);
        return NULL;
    }

    if (cond[0] == '\0') {
        error_state_add(parser_errors, kw.line, kw.col,
            "Expected condition inside while()");
    }

    Token lb = lexer_next(lexer);
    while (lb.type == TOKEN_NEWLINE) lb = lexer_next(lexer);
    if (lb.type != TOKEN_LBRACE) {
        error_state_add(parser_errors, lb.line, lb.col,
            "Expected '{' after while condition");
        skip_to_newline(lexer);
        return NULL;
    }

    ASTNode *node = create_node(NODE_WHILE, "", cond);
    node->line = kw.line; node->col = kw.col;
    node->v_sl=csl; node->v_sc=csc; node->v_el=cel; node->v_ec=cec;
    node->var_type = ctype;
    node->is_expr = 1;
    if(csl>0&&csc>0&&cel>0&&cec>0){ char *_sx=ltng_src_slice(lexer->source,csl,csc,cel,cec); if(_sx){ node->src_expr=_sx; } }
    g_break_depth++;
    node->body = parse_block(lexer, table, 1);
    g_break_depth--;
    (void)kw;
    return node;
}

ASTNode *parse_do_while(Lexer *lexer, SymbolTable *table) {
    Token kw = lexer_next(lexer);

    Token lb = lexer_next(lexer);
    while (lb.type == TOKEN_NEWLINE) lb = lexer_next(lexer);
    if (lb.type != TOKEN_LBRACE) {
        error_state_add(parser_errors, lb.line, lb.col,
            "Expected '{' after do");
        skip_to_newline(lexer);
        return NULL;
    }

    ASTNode *node = create_node(NODE_DO_WHILE, "", "");
    node->line = kw.line; node->col = kw.col;
    g_break_depth++;
    node->body = parse_block(lexer, table, 1);
    g_break_depth--;

    Token wh = lexer_peek(lexer);
    while (wh.type == TOKEN_NEWLINE) {
        lexer_next(lexer);
        wh = lexer_peek(lexer);
    }
    if (wh.type == TOKEN_WHILE) {
        lexer_next(lexer);
    } else {
        error_state_add(parser_errors, wh.line, wh.col,
            "Expected 'while' after do block");
        skip_to_newline(lexer);
        return node;
    }

    Token lp = lexer_next(lexer);
    if (lp.type != TOKEN_LPAREN) {
        error_state_add(parser_errors, lp.line, lp.col,
            "Expected '(' after while");
        skip_to_newline(lexer);
        return node;
    }

    char *cond = (char*)malloc(256); int cond_cap256 = 256; if(cond) cond[0]=0;
    int csl=0,csc=0,cel=0,cec=0;
    cond[0] = '\0';
    VarType ctype = TYPE_INT;
    if (lexer->current + 1 < lexer->count) {
        Token _ct = lexer->tokens[lexer->current];
        Token _nt = lexer->tokens[lexer->current + 1];
        if ((_ct.type == TOKEN_IDENT || token_is_name(_ct)) && _nt.type == TOKEN_RPAREN &&
            !is_bool_value(_ct.value) && strcmp(_ct.value, "typeof") != 0) {
            char *_cm = mangle_name_alloc(_ct.value);
            if (symbol_table_has(table, _cm)) {
                VarType _cvt = symbol_table_get(table, _cm);
                int _dyn = 0;
                if (_cvt == TYPE_NULL || _cvt == TYPE_STRING || _cvt == TYPE_CHAR || _cvt == TYPE_OBJECT) _dyn = 1;
                if (symbol_table_is_param(table, _cm) && !symbol_table_get_locked(table, _cm)) {
                    VarType _pdt = effective_param_default_type(_ct.value, _cvt);
                    if (_pdt == _cvt) _dyn = 1;
                }
                if (_dyn) {
                    lexer_next(lexer);
                    const char *_cn = symbol_table_get_cname(table, _cm);
                    SNPRINTF_FULL(cond, (int){0}, "_ltng_str_truthy(%s)", _cn ? _cn : _cm);
                    ctype = TYPE_STRING;
                }
            }
        }
    }
    if (cond[0] == '\0') {
        ctype = collect_expression(lexer, table, &cond, &cond_cap256, 1, 0, &csl,&csc,&cel,&cec);
        if (ctype == TYPE_STRING || ctype == TYPE_CHAR || ctype == TYPE_OBJECT || ctype == TYPE_NULL) {
            char *_tc = _ltng_cfmt("_ltng_str_truthy(%s)", cond);
            if(_tc){ free(cond); cond = _tc; }
        }
    }
    { free(node->value); node->value = ltng_strdup(cond); }
    node->v_sl=csl; node->v_sc=csc; node->v_el=cel; node->v_ec=cec;
    node->var_type = ctype;
    node->is_expr = 1;
    if(csl>0&&csc>0&&cel>0&&cec>0){ char *_sx=ltng_src_slice(lexer->source,csl,csc,cel,cec); if(_sx){ node->src_expr=_sx; } }

    Token rp = lexer_next(lexer);
    if (rp.type != TOKEN_RPAREN) {
        error_state_add(parser_errors, rp.line, rp.col,
            "Expected ')' after while condition");
        skip_to_newline(lexer);
        return node;
    }
    (void)kw;
    return node;
}


ASTNode *parse_for(Lexer *lexer, SymbolTable *table) {
    Token kw = lexer_next(lexer);

    Token lp = lexer_next(lexer);
    if (lp.type != TOKEN_LPAREN) {
        error_state_add(parser_errors, lp.line, lp.col,
            "Expected '(' after for");
        skip_to_newline(lexer);
        return NULL;
    }

    /* Iterator variable */
    Token var_tok = lexer_next(lexer);
    if (var_tok.type != TOKEN_IDENT && !token_is_name(var_tok)) {
        error_state_add(parser_errors, var_tok.line, var_tok.col,
            "Expected loop variable name after 'for ('");
        skip_to_newline(lexer);
        return NULL;
    }
    if (is_ltng_reserved(var_tok.value) && strcmp(var_tok.value, "in") != 0) {
        error_state_add(parser_errors, var_tok.line, var_tok.col,
            "Cannot use reserved word as loop variable");
        skip_to_newline(lexer);
        return NULL;
    }

    Token next_tok = lexer_peek(lexer);
    if (next_tok.type == TOKEN_IN) {
        /* for-each: for (x in arr) { ... } or for (x in arr.copy()/slice()) */
        lexer_next(lexer); /* consume 'in' */
        Token arr_tok = lexer_peek(lexer);
        char *am = NULL;
        if (arr_tok.type == TOKEN_LBRACKET) {
            /* for (x in [1,2,3]) */
            lexer_next(lexer); /* consume [ */
            static int _fi_lit = 0; _fi_lit++;
            char *tmpname = _ltng_cfmt("__fi_lit%d", _fi_lit);
            char *tmpm = mangle_name_alloc(tmpname);
            free(tmpname);
            ASTNode *arr = create_node(NODE_ARRAY_LIT, tmpm, "");
            if (!parse_array_literal(lexer, table, arr)) {
                error_state_add(parser_errors, arr_tok.line, arr_tok.col, "Invalid array literal in for-in");
                skip_to_newline(lexer);
                return NULL;
            }
            symbol_table_add(table, tmpm, TYPE_ARRAY);
            symbol_table_set_array_dims(table, tmpm, arr->array_dim_count, arr->array_dims);
            symbol_table_set_array_elem_type(table, tmpm, arr->array_elem_type); symbol_table_set_array_allowed_types(table, tmpm, arr->array_allowed_types);
            const char *cname = symbol_table_get_cname(table, tmpm);
            ASTNode *letn = create_node(NODE_LET, cname, arr->value);
            letn->var_type = TYPE_ARRAY;
            letn->array_dim_count = arr->array_dim_count;
            letn->array_dims = malloc(arr->array_dim_count * sizeof(int));
            for (int d = 0; d < arr->array_dim_count; d++) letn->array_dims[d] = arr->array_dims[d];
            letn->array_elem_count = arr->array_elem_count;
            letn->array_elem_type = arr->array_elem_type; letn->array_allowed_types = arr->array_allowed_types;
            letn->is_expr = 0;
            emit(letn);
            am = tmpm;
        } else if (arr_tok.type == TOKEN_IDENT || token_is_name(arr_tok)) {
            lexer_next(lexer);
            am = mangle_name_alloc(arr_tok.value);
            /* Handle arr.copy() / arr.slice(...) as temp iterable */
            if (lexer_peek(lexer).type == TOKEN_DOT) {
                int saved = lexer->current;
                lexer_next(lexer); /* . */
                Token mname = lexer_next(lexer);
                if (token_is_name(mname) && (strcmp(mname.value, "copy") == 0 || strcmp(mname.value, "slice") == 0) &&
                    lexer_peek(lexer).type == TOKEN_LPAREN) {
                    lexer_next(lexer); /* ( */
                    char *start_expr = NULL; char *end_expr = NULL;
                    if (strcmp(mname.value, "slice") == 0) {
                        start_expr = (char*)malloc(256); int start_expr_cap256 = 256; if(start_expr) start_expr[0]=0;
                        collect_expression(lexer, table, &start_expr, &start_expr_cap256, 1, 1, NULL,NULL,NULL,NULL);
                        if (lexer_peek(lexer).type == TOKEN_COMMA) lexer_next(lexer);
                        end_expr = (char*)malloc(256); int end_expr_cap256 = 256; if(end_expr) end_expr[0]=0;
                        collect_expression(lexer, table, &end_expr, &end_expr_cap256, 1, 0, NULL,NULL,NULL,NULL);
                    }
                    if (lexer_peek(lexer).type == TOKEN_RPAREN) lexer_next(lexer);
                    /* create temp array */
                    static int _fi = 0; _fi++;
                    char *tmpname = _ltng_cfmt("__fi_tmp%d", _fi);
                    char *tmpm = mangle_name_alloc(tmpname);
                    free(tmpname);
                    symbol_table_add(table, tmpm, TYPE_ARRAY);
                    VarType src_et = symbol_table_get_array_elem_type(table, am);
                    symbol_table_set_array_elem_type(table, tmpm, src_et);
                    int *_dims=NULL; int _dc=0;
                    if (symbol_table_get_array_dims(table, am, &_dims, &_dc)) symbol_table_set_array_dims(table, tmpm, _dc, _dims);
                    /* emit copy/slice into temp; -1 sentinel tells codegen to declare temp */
                    ASTNode *tn = create_node(strcmp(mname.value,"copy")==0 ? NODE_ARRAY_COPY : NODE_ARRAY_SLICE, tmpm, am);
                    if (strcmp(mname.value, "slice") == 0) {
                        char *idx = _ltng_cfmt("%s,%s", start_expr ? start_expr : "0", end_expr ? end_expr : "0");
                        free(tn->array_index); tn->array_index = idx ? idx : ltng_strdup("0,0");
                    }
                    tn->var_type = TYPE_ARRAY;
                    tn->array_elem_type = src_et; tn->array_allowed_types = symbol_table_get_array_allowed_types(table, am);
                    symbol_table_set_array_allowed_types(table, tmpm, tn->array_allowed_types);
                    tn->array_elem_count = -1; /* declare temp */
                    tn->is_expr = 1;
                    emit(tn);
                    free(start_expr);
                    free(end_expr);
                    free(am);
                    am = tmpm;
                } else if (token_is_name(mname)) {
                    /* obj.field where field is TYPE_ARRAY */
                    const char *_fc = symbol_table_get_cname(table, am);
                    ObjSchema *_osc = obj_lookup(_fc ? _fc : am);
                    if (!_osc) _osc = obj_lookup(am);
                    int _ft = -1; VarType _fet = TYPE_NULL;
                    if (_osc) { for(int oi=0;oi<_osc->count;oi++){ if(strcmp(_osc->fields[oi].name,mname.value)==0){ _ft=_osc->fields[oi].type; _fet=_osc->fields[oi].array_elem_type; break; } } }
                    if (_ft == TYPE_ARRAY) {
                        char *fv = obj_resolve_field_alloc(_fc ? _fc : am, mname.value);
                        static int _fi_f = 0; _fi_f++;
                        char *tmpname = _ltng_cfmt("__fi_fld%d", _fi_f);
                        char *tmpm = mangle_name_alloc(tmpname); free(tmpname);
                        symbol_table_add(table, tmpm, TYPE_ARRAY);
                        symbol_table_set_array_elem_type(table, tmpm, _fet);
                        ASTNode *letn = create_node(NODE_LET, tmpm, fv);
                        letn->var_type = TYPE_ARRAY; letn->is_expr = 1; letn->array_elem_count = 0; letn->is_borrowed = 1;
                        emit(letn);
                        free(fv); free(am); am = tmpm;
                        /* do not rewind - we consumed dot and field name */
                    } else {
                        lexer->current = saved;
                    }
                } else {
                    lexer->current = saved;
                }
            }
            /* Handle arr() call returning array: for (x in make()) */
            if (lexer_peek(lexer).type == TOKEN_LPAREN && is_callable_ident(table, arr_tok.value) &&
                !is_type_conversion(arr_tok.value)) {
                free(am);
                am = NULL;
                int saved_call = lexer->current - 1; /* at ident */
                lexer->current = saved_call;
                Token fname = lexer_next(lexer);
                lexer_next(lexer); /* consume ( */
                ASTNode *call = parse_call_node(lexer, table, fname.value, fname.line, fname.col, NULL);
                char *cexpr = (char*)malloc(256); if(cexpr) cexpr[0]=0; int cexpr_cap = 256;
                build_call_cexpr(call, &cexpr, &cexpr_cap, table);
                /* Handle chained calls like f()() */
                while (lexer_peek(lexer).type == TOKEN_LPAREN) {
                    int cline = lexer_peek(lexer).line, ccol = lexer_peek(lexer).col;
                    lexer_next(lexer); /* consume ( */
                    ASTNode *args = NULL, *last = NULL;
                    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                        while (1) {
                            char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                            VarType arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                            ASTNode *argn = create_node(NODE_PARAM, "", arg_expr);
                            argn->var_type = arg_type; argn->is_expr = 1;
                            if (!args) { args = argn; last = argn; } else { last->next = argn; last = argn; }
                            if (lexer_peek(lexer).type == TOKEN_COMMA) { lexer_next(lexer); continue; }
                            break;
                        }
                    }
                    if (lexer_peek(lexer).type == TOKEN_RPAREN) lexer_next(lexer);
                    ASTNode *chain = create_node(NODE_CALL, "", "");
                    chain->args = args; chain->line = cline; chain->col = ccol;
                    char *inner = cexpr;
                    cexpr = (char*)malloc(256); if(cexpr) cexpr[0]=0; cexpr_cap = 256;
                    build_call_cexpr(chain, &cexpr, &cexpr_cap, table);
                    /* build_call_cexpr for NODE_CALL with empty name uses chain->name; we need to wrap inner */
                    /* rebuild as inner(args...) */
                    free(cexpr);
                    cexpr = (char*)malloc(256); if(cexpr) cexpr[0]=0; cexpr_cap = 256;
                    {
                        int pos = 0;
                        { char *_ic = ltng_strdup(inner ? inner : ""); pos += snprintf(cexpr + pos, cexpr_cap - pos, "(%s)(", _ic); free(_ic); }
                        for (ASTNode *a = args; a; a = a->next) {
                            if (a != args) pos += snprintf(cexpr + pos, cexpr_cap - pos, ", ");
                            const char *av = a->value ? a->value : "0";
                            int al = strlen(av);
                            if (pos + al + 4 >= cexpr_cap) { cexpr_cap = (pos + al + 4) * 2; char *nb = realloc(cexpr, cexpr_cap); if(nb) cexpr = nb; }
                            pos += snprintf(cexpr + pos, cexpr_cap - pos, "%s", av);
                        }
                        snprintf(cexpr + pos, cexpr_cap - pos, ")");
                    }
                    free(inner);
                    free_node_list(chain);
                }
                VarType _cr = TYPE_STRING;
                int _chained_fi = append_immediate_call_chains(lexer, table, &cexpr, &cexpr_cap, &_cr);
                (void)_chained_fi;
                if (lexer_peek(lexer).type == TOKEN_RPAREN) {
                    /* leave RPAREN for for-in header to consume */
                    static int _fi_call = 0; _fi_call++;
                    char *tmpname = _ltng_cfmt("__fi_call%d", _fi_call);
                    char *tmpm = mangle_name_alloc(tmpname);
                    free(tmpname);
                    symbol_table_add(table, tmpm, TYPE_ARRAY);
                    VarType et = TYPE_NULL;
                    int et_allowed = 0;
                    if (infer_function_array_elem_type(fname.value, &et, &et_allowed)) {
                        /* got elem type */
                    }
                    symbol_table_set_array_elem_type(table, tmpm, et);
                    symbol_table_set_array_allowed_types(table, tmpm, et_allowed);
                    ASTNode *letn = create_node(NODE_LET, tmpm, cexpr);
                    letn->var_type = TYPE_ARRAY;
                    letn->is_expr = 1;
                    letn->array_elem_count = 0; /* ah-unpack path */
                    emit(letn);
                    am = tmpm;
                } else {
                    /* not a sole call before ')'; fall back */
                    free(cexpr);
                    lexer->current = saved_call + 1;
                    am = mangle_name_alloc(arr_tok.value);
                }
            }
        } else {
            /* General array expression fallback: for (x in (make().copy())) etc. */
            int _fi_saved = lexer->current;
            char *_fi_expr = (char*)malloc(256); int _fi_expr_cap256 = 256; if(_fi_expr) _fi_expr[0]=0;
            VarType _fi_et = collect_expression(lexer, table, &_fi_expr, &_fi_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
            if (_fi_et == TYPE_ARRAY && lexer_peek(lexer).type == TOKEN_RPAREN) {
                static int _fi_gen = 0; _fi_gen++;
                char *tmpname = _ltng_cfmt("__fi_gen%d", _fi_gen);
                char *tmpm = mangle_name_alloc(tmpname); free(tmpname);
                symbol_table_add(table, tmpm, TYPE_ARRAY);
                symbol_table_set_array_elem_type(table, tmpm, TYPE_NULL);
                ASTNode *letn = create_node(NODE_LET, tmpm, _fi_expr);
                letn->var_type = TYPE_ARRAY; letn->is_expr = 1; letn->array_elem_count = 0;
                emit(letn);
                am = tmpm;
            } else {
                free(_fi_expr);
                lexer->current = _fi_saved;
                error_state_add(parser_errors, arr_tok.line, arr_tok.col,
                    "Expected array variable name after 'in'");
                skip_to_newline(lexer);
                return NULL;
            }
        }
        if (!symbol_table_has(table, am) || symbol_table_get(table, am) != TYPE_ARRAY) {
            error_state_add(parser_errors, arr_tok.line, arr_tok.col,
                "for-in expects an array variable");
            skip_to_newline(lexer);
            return NULL;
        }
        Token rp = lexer_next(lexer);
        if (rp.type != TOKEN_RPAREN) {
            error_state_add(parser_errors, rp.line, rp.col,
                "Expected ')' after for-in header");
            skip_to_newline(lexer);
            return NULL;
        }
        Token lb = lexer_next(lexer);
        while (lb.type == TOKEN_NEWLINE) lb = lexer_next(lexer);
        if (lb.type != TOKEN_LBRACE) {
            error_state_add(parser_errors, lb.line, lb.col,
                "Expected '{' after for-in header");
            skip_to_newline(lexer);
            return NULL;
        }
        char *mangled = mangle_name_alloc(var_tok.value);
        VarType elem_vt = symbol_table_get_array_elem_type(table, am);
        /* Keep unknown/complex elem types as dynamic so handle strings (ah/objh) work safely. */
        Scope *loop_scope = (Scope *)malloc(sizeof(Scope));
        if (!loop_scope) {
            error_state_add(parser_errors, var_tok.line, var_tok.col, "Memory allocation failed");
            return NULL;
        }
        scope_init(loop_scope, table, 0);
        VarType loop_vt = elem_vt;
        if (loop_vt == TYPE_OBJECT) loop_vt = TYPE_NULL;
        /* ARRAY elem: keep as TYPE_ARRAY so array ops work; codegen unboxes/reboxes ah handles */
        if (loop_vt == TYPE_ARRAY) {
            symbol_table_add(loop_scope, mangled, TYPE_ARRAY);
            symbol_table_set_array_dims(loop_scope, mangled, 1, (int[]){0});
            symbol_table_set_array_elem_type(loop_scope, mangled, TYPE_NULL);
        } else if (loop_vt != TYPE_STRING && loop_vt != TYPE_NULL)
            symbol_table_add(loop_scope, mangled, loop_vt);
        else
            symbol_table_add_local(loop_scope, mangled, loop_vt);
        const char *cname = symbol_table_get_cname(loop_scope, mangled);
        const char *acname = symbol_table_get_cname(table, am);
        ASTNode *node = create_node(NODE_FOR, cname, "");
    node->line = kw.line; node->col = kw.col;
        node->var_type = loop_vt;
        node->array_elem_type = elem_vt; /* preserve source elem type for codegen (jagged ah unbox) */
        { free(node->for_var); node->for_var = ltng_strdup(var_tok.value); }
        { free(node->for_start); node->for_start = ltng_strdup(acname); }
        node->for_step_op = 'E';
        g_break_depth++;
        node->body = parse_block(lexer, loop_scope, 1);
        g_break_depth--;
        (void)kw;
        return node;
    }

    if (next_tok.type != TOKEN_FROM) {
        error_state_add(parser_errors, next_tok.line, next_tok.col,
            "Expected 'from' or 'in' in for loop");
        skip_to_newline(lexer);
        return NULL;
    }
    lexer_next(lexer); /* consume 'from' */

    /* Start expression */
    char *start_expr = (char*)malloc(256); int start_expr_cap256 = 256; if(start_expr) start_expr[0]=0;
    int ssl=0,ssc=0,sel=0,sec=0;
    VarType start_type = collect_expression(lexer, table, &start_expr, &start_expr_cap256, 1, 0, &ssl,&ssc,&sel,&sec);

    Token to_tok = lexer_next(lexer);
    if (to_tok.type != TOKEN_TO) {
        error_state_add(parser_errors, to_tok.line, to_tok.col,
            "Expected 'to' in for loop");
        skip_to_newline(lexer);
        return NULL;
    }

    /* End expression - stop at step or ) */
    char *end_expr = (char*)malloc(256); int end_expr_cap256 = 256; if(end_expr) end_expr[0]=0;
    int esl=0,esc=0,eel=0,eec=0;
    VarType end_type = collect_expression(lexer, table, &end_expr, &end_expr_cap256, 1, 0, &esl,&esc,&eel,&eec);

    /* Optional step */
    char *step_expr = (char*)malloc(256); int step_expr_cap256 = 256; if(step_expr) SNPRINTF_FULL(step_expr, (int){0}, "%s", "1");
    int stsl=0,stsc=0,stel=0,stec=0;
    char step_op = '+';
    Token next = lexer_peek(lexer);
    if (next.type == TOKEN_STEP) {
        lexer_next(lexer);
        Token sop = lexer_peek(lexer);
        if (sop.type == TOKEN_PLUS) {
            step_op = '+'; lexer_next(lexer);
        } else if (sop.type == TOKEN_MINUS) {
            step_op = '-'; lexer_next(lexer);
        } else if (sop.type == TOKEN_STAR) {
            step_op = '*'; lexer_next(lexer);
        } else if (sop.type == TOKEN_SLASH) {
            step_op = '/'; lexer_next(lexer);
        } else if (sop.type == TOKEN_PERCENT) {
            error_state_add(parser_errors, sop.line, sop.col,
                "'%' is not allowed in for loop step");
            lexer_next(lexer);
            step_op = '+';
        } else {
            /* plain number/expression means additive */
            step_op = '+';
        }
        collect_expression(lexer, table, &step_expr, &step_expr_cap256, 1, 0, &stsl,&stsc,&stel,&stec);
        if (step_expr[0] == '\0') {
            strcpy(step_expr, "1");
        }
    }

    Token rp = lexer_next(lexer);
    if (rp.type != TOKEN_RPAREN) {
        error_state_add(parser_errors, rp.line, rp.col,
            "Expected ')' after for loop header");
        skip_to_newline(lexer);
        return NULL;
    }

    Token lb = lexer_next(lexer);
    while (lb.type == TOKEN_NEWLINE) lb = lexer_next(lexer);
    if (lb.type != TOKEN_LBRACE) {
        error_state_add(parser_errors, lb.line, lb.col,
            "Expected '{' after for loop header");
        skip_to_newline(lexer);
        return NULL;
    }

    /* Add loop variable to loop scope */
    char *mangled = mangle_name_alloc(var_tok.value);
    /* determine type - prefer int if both int, else float; num wins for num ranges */
    VarType var_type = TYPE_INT;
    if (start_type == TYPE_NUM || end_type == TYPE_NUM) var_type = TYPE_NUM;
    else if (start_type == TYPE_FLOAT || end_type == TYPE_FLOAT) var_type = TYPE_FLOAT;

    Scope *loop_scope = table; /* use parent scope per language rule */
    symbol_table_add_local(loop_scope, mangled, var_type);
    const char *cname = symbol_table_get_cname(loop_scope, mangled);

    ASTNode *node = create_node(NODE_FOR, cname, "");
    node->line = kw.line; node->col = kw.col;
    node->fs_sl=ssl; node->fs_sc=ssc; node->fs_el=sel; node->fs_ec=sec;
    node->fe_sl=esl; node->fe_sc=esc; node->fe_el=eel; node->fe_ec=eec;
    node->fst_sl=stsl; node->fst_sc=stsc; node->fst_el=stel; node->fst_ec=stec;
    node->var_type = var_type;
    { free(node->for_var); node->for_var = ltng_strdup(var_tok.value); }
    { free(node->for_start); node->for_start = ltng_strdup(start_expr); }
    { free(node->for_end); node->for_end = ltng_strdup(end_expr); }
    { free(node->for_step); node->for_step = ltng_strdup(step_expr); }
    node->for_step_op = step_op;
    g_break_depth++;
    node->body = parse_block(lexer, loop_scope, 1);
    g_break_depth--;
    (void)kw;
    return node;
}

ASTNode *parse_else_chain(Lexer *lexer, SymbolTable *table) {
    int saved = lexer->current;
    while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
    Token t = lexer_peek(lexer);

    if (t.type == TOKEN_ELSE) {
        lexer_next(lexer);
        if (lexer_peek(lexer).type == TOKEN_IF) {
            return parse_if_core(lexer, table);
        }
        Token lb = lexer_next(lexer);
        while (lb.type == TOKEN_NEWLINE) lb = lexer_next(lexer);
        if (lb.type != TOKEN_LBRACE) {
            error_state_add(parser_errors, lb.line, lb.col,
                "Expected '{' after 'else'");
            return NULL;
        }
        ASTNode *else_node = create_node(NODE_ELSE, "", "");
        else_node->line = t.line; else_node->col = t.col;
        else_node->body = parse_block(lexer, table, 1);
        return else_node;
    }

    lexer->current = saved;
    return NULL;
}

ASTNode *parse_if_core(Lexer *lexer, SymbolTable *table) {
    Token kw = lexer_next(lexer);

    Token lp = lexer_next(lexer);
    if (lp.type != TOKEN_LPAREN) {
        error_state_add(parser_errors, lp.line, lp.col,
            "Expected '(' after if");
        skip_to_newline(lexer);
        return NULL;
    }

    char *cond = (char*)malloc(256); int cond_cap256 = 256; if(cond) cond[0]=0;
    int csl=0,csc=0,cel=0,cec=0;
    cond[0] = '\0';
    VarType ctype = TYPE_INT;
    if (lexer->current + 1 < lexer->count) {
        Token _ct = lexer->tokens[lexer->current];
        Token _nt = lexer->tokens[lexer->current + 1];
        if ((_ct.type == TOKEN_IDENT || token_is_name(_ct)) && _nt.type == TOKEN_RPAREN &&
            !is_bool_value(_ct.value) && strcmp(_ct.value, "typeof") != 0) {
            char *_cm = mangle_name_alloc(_ct.value);
            if (symbol_table_has(table, _cm)) {
                VarType _cvt = symbol_table_get(table, _cm);
                int _dyn = 0;
                if (_cvt == TYPE_NULL || _cvt == TYPE_STRING || _cvt == TYPE_CHAR || _cvt == TYPE_OBJECT) _dyn = 1;
                if (symbol_table_is_param(table, _cm) && !symbol_table_get_locked(table, _cm)) {
                    VarType _pdt = effective_param_default_type(_ct.value, _cvt);
                    if (_pdt == _cvt) _dyn = 1;
                }
                if (_dyn) {
                    lexer_next(lexer);
                    const char *_cn = symbol_table_get_cname(table, _cm);
                    SNPRINTF_FULL(cond, (int){0}, "_ltng_str_truthy(%s)", _cn ? _cn : _cm);
                    ctype = TYPE_STRING;
                }
            }
        }
    }
    if (cond[0] == '\0') {
        ctype = collect_expression(lexer, table, &cond, &cond_cap256, 1, 0, &csl,&csc,&cel,&cec);
        if (ctype == TYPE_STRING || ctype == TYPE_CHAR || ctype == TYPE_OBJECT || ctype == TYPE_NULL) {
            char *_tc = _ltng_cfmt("_ltng_str_truthy(%s)", cond);
            if(_tc){ free(cond); cond = _tc; }
        }
    }

    Token rp = lexer_next(lexer);
    if (rp.type != TOKEN_RPAREN) {
        error_state_add(parser_errors, rp.line, rp.col,
            "Expected ')' after if condition");
        skip_to_newline(lexer);
        return NULL;
    }

    if (cond[0] == '\0') {
        error_state_add(parser_errors, kw.line, kw.col,
            "Expected condition inside if()");
    }

    Token lb = lexer_next(lexer);
    while (lb.type == TOKEN_NEWLINE) lb = lexer_next(lexer);
    if (lb.type != TOKEN_LBRACE) {
        error_state_add(parser_errors, lb.line, lb.col,
            "Expected '{' after if condition");
        skip_to_newline(lexer);
        return NULL;
    }

    ASTNode *node = create_node(NODE_IF, "", cond);
    node->line = kw.line; node->col = kw.col;
    node->v_sl=csl; node->v_sc=csc; node->v_el=cel; node->v_ec=cec;
    node->var_type = ctype;
    node->is_expr = 1;
    if(csl>0&&csc>0&&cel>0&&cec>0){ char *_sx=ltng_src_slice(lexer->source,csl,csc,cel,cec); if(_sx){ node->src_expr=_sx; } }
    node->body = parse_block(lexer, table, 1);
    node->orelse = parse_else_chain(lexer, table);
    (void)kw;
    return node;
}

ASTNode *parse_block(Lexer *lexer, SymbolTable *table, int is_control) {
    ASTNode *saved = g_list;
    g_list = NULL;
    Scope *child = NULL;
    int owns_child = 0;
    if (is_control) {
        /* conditionals/loops use parent scope */
        child = table;
        owns_child = 0;
    } else {
        child = (Scope *)malloc(sizeof(Scope));
        if (!child) {
            error_state_add(parser_errors, 0, 0, "Memory allocation failed");
            return NULL;
        }
        scope_init(child, table, is_control);
        owns_child = 1;
    }

    while (1) {
        Token t = lexer_peek(lexer);
        if (t.type == TOKEN_EOF) {
            error_state_add(parser_errors, t.line, t.col,
                "Expected '}' to close block");
            break;
        }
        if (t.type == TOKEN_RBRACE) {
            lexer_next(lexer);
            break;
        }
        if (t.type == TOKEN_CASE || t.type == TOKEN_DEFAULT) {
            break;
        }
        if (t.type == TOKEN_NEWLINE) {
            lexer_next(lexer);
            continue;
        }
        parse_statement(lexer, child);
        if (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
    }

    ASTNode *result = g_list;
    g_list = saved;
    if (owns_child) free(child);
    return reverse_list(result);
}

/* -------- Phase 4: structured exception handling -------- */

static void parse_exception_decl(Lexer *lexer) {
    Token kw = lexer_next(lexer); /* exception */
    (void)kw;
    Token name = lexer_next(lexer);
    if (name.type != TOKEN_IDENT && !token_is_name(name)) {
        error_state_add(parser_errors, name.line, name.col, "Expected exception name");
        skip_to_newline(lexer);
        return;
    }
    char *ename = ltng_strdup(name.value);
    char *parent = ltng_strdup("Error");
    char **fields = NULL; int fcount = 0; int fcap = 0;

    Token t = lexer_peek(lexer);
    if (t.type == TOKEN_EXTENDS) {
        lexer_next(lexer);
        Token p = lexer_next(lexer);
        if (p.type == TOKEN_IDENT && !token_is_name(p)) {
            /* unlikely */
        }
        if (p.type == TOKEN_IDENT || token_is_name(p)) {
            free(parent); parent = ltng_strdup(p.value);
        } else {
            error_state_add(parser_errors, p.line, p.col, "Expected parent exception name after extends");
        }
        t = lexer_peek(lexer);
    }
    if (t.type == TOKEN_LBRACE) {
        lexer_next(lexer); /* { */
        skip_newlines(lexer);
        while (lexer_peek(lexer).type != TOKEN_RBRACE && lexer_peek(lexer).type != TOKEN_EOF) {
            skip_newlines(lexer);
            Token f = lexer_peek(lexer);
            if (f.type == TOKEN_RBRACE) break;
            if (f.type == TOKEN_IDENT || token_is_name(f)) {
                f = lexer_next(lexer);
                if (fcount >= fcap) { int nc = fcap?fcap*2:8; char **nf=(char**)realloc(fields,nc*sizeof(char*)); if(!nf) break; fields=nf; fcap=nc; }
                fields[fcount++] = ltng_strdup(f.value);
                /* optional comma or newline */
                if (lexer_peek(lexer).type == TOKEN_COMMA) lexer_next(lexer);
                skip_newlines(lexer);
                continue;
            }
            error_state_add(parser_errors, f.line, f.col, "Expected field name in exception declaration");
            lexer_next(lexer);
        }
        if (lexer_peek(lexer).type == TOKEN_RBRACE) lexer_next(lexer);
    }

    ltng_exc_type_register(ename, parent, fields, fcount);
    /* also register custom fields as known exc extras */
    for (int i=0;i<fcount;i++) ltng_exc_extra_register(fields[i], TYPE_STRING);

    for (int i=0;i<fcount;i++) free(fields[i]);
    free(fields);
    free(ename);
    free(parent);
    skip_to_newline(lexer);
}

void skip_newlines(Lexer *lexer) {
    while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
}


void objschema_ensure(ObjSchema *s, int n) {
    if (!s || n <= s->cap) return;
    int nc = s->cap ? s->cap * 2 : 8;
    while (nc < n) nc *= 2;
    ObjField *nf = (ObjField*)realloc(s->fields, nc * sizeof(ObjField));
    if (!nf) return;
    for (int i = s->cap; i < nc; i++) { nf[i].name = ltng_strdup(""); nf[i].value = ltng_strdup(""); nf[i].type = TYPE_NULL; nf[i].array_elem_count=0; nf[i].array_dim_count=0; nf[i].array_dims=NULL; nf[i].array_elem_type=TYPE_NULL; }
    s->fields = nf; s->cap = nc;
}
void build_catch_schema(const char *cname) {
    ObjSchema schema;
    memset(&schema, 0, sizeof(schema));
    schema.var = ltng_strdup("");
    schema.default_val = ltng_strdup("");
    static const char *field_names[] = {
        "type", "message", "trace", "stack", "line", "column", "function", "value"
    };
    static const VarType field_types[] = {
        TYPE_STRING, TYPE_STRING, TYPE_STRING, TYPE_STRING, TYPE_INT, TYPE_INT, TYPE_STRING, TYPE_STRING
    };
    int n = (int)(sizeof(field_names) / sizeof(field_names[0]));
    objschema_ensure(&schema, n);
    for (int i = 0; i < n; i++) {
        free(schema.fields[i].name); schema.fields[i].name = ltng_strdup(field_names[i]);
        schema.fields[i].type = field_types[i];
        free(schema.fields[i].value); schema.fields[i].value = ltng_strdup("");
    }
    schema.count = n;
    free(schema.var); schema.var = ltng_strdup(cname);
    ltng_exc_merge_extras_into_schema(&schema);
    obj_build_all(&schema);
    obj_register(cname, &schema);
}

ASTNode *parse_try(Lexer *lexer, SymbolTable *table) {
    Token kw = lexer_next(lexer); /* try */

    skip_newlines(lexer);
    Token lb = lexer_next(lexer);
    while (lb.type == TOKEN_NEWLINE) lb = lexer_next(lexer);
    if (lb.type != TOKEN_LBRACE) {
        error_state_add(parser_errors, lb.line, lb.col,
            "Expected '{' after 'try'");
        skip_to_newline(lexer);
        return NULL;
    }

    ASTNode *node = create_node(NODE_TRY, "", "");
    node->line = kw.line; node->col = kw.col;
    node->body = parse_block(lexer, table, 0);

    int have_catch = 0;
    int have_else = 0;
    int have_finally = 0;
    ASTNode *catch_tail = NULL;

    /* Optional catch clauses. Newlines between '}'/'catch' are allowed. */
    skip_newlines(lexer);
    while (lexer_peek(lexer).type == TOKEN_CATCH) {
        lexer_next(lexer); /* catch */
        have_catch = 1;

        ASTNode *cn = create_node(NODE_PARAM, "", "");
        cn->line = lexer_peek(lexer).line; cn->col = lexer_peek(lexer).col;
        char *catch_var_src = NULL;
        int has_var = 0;

        Token t = lexer_peek(lexer);
        if (t.type == TOKEN_LPAREN) {
            lexer_next(lexer); /* ( */
            Token first = lexer_next(lexer);
            if (!token_is_name(first) || is_ltng_reserved(first.value)) {
                char *msg = _ltng_cfmt("Expected catch variable name, got '%s'", first.value ? first.value : "");
                error_state_add(parser_errors, first.line, first.col, msg ? msg : "Expected catch variable name");
                free(msg);
            } else {
                Token second = lexer_peek(lexer);
                if (second.type == TOKEN_COMMA) {
                    /* catch (TypeA, TypeB e) */
                    char *types = ltng_strdup(first.value);
                    while (lexer_peek(lexer).type == TOKEN_COMMA) {
                        lexer_next(lexer); /* , */
                        Token tn = lexer_next(lexer);
                        if (!token_is_name(tn) || is_ltng_reserved(tn.value)) {
                            error_state_add(parser_errors, tn.line, tn.col, "Expected catch type name");
                            break;
                        }
                        if (lexer_peek(lexer).type == TOKEN_RPAREN) {
                            /* last ident before RPAREN is var name */
                            free(catch_var_src); catch_var_src = ltng_strdup(tn.value);
                            has_var = 1;
                            break;
                        }
                        if (lexer_peek(lexer).type == TOKEN_COMMA) {
                            /* another type */
                            char *nt = _ltng_cfmt("%s|%s", types, tn.value);
                            free(types); types = nt ? nt : ltng_strdup("");
                            continue;
                        }
                        /* next token is not comma/rparen - tn is a type, and next should be var */
                        {
                            char *nt = _ltng_cfmt("%s|%s", types, tn.value);
                            free(types); types = nt ? nt : ltng_strdup("");
                        }
                        Token vn = lexer_peek(lexer);
                        if (token_is_name(vn) && !is_ltng_reserved(vn.value) && vn.type != TOKEN_RPAREN) {
                            lexer_next(lexer);
                            free(catch_var_src); catch_var_src = ltng_strdup(vn.value);
                            has_var = 1;
                        }
                        break;
                    }
                    { free(cn->catch_type); cn->catch_type = types; }
                } else if (token_is_name(second) && !is_ltng_reserved(second.value) && second.type != TOKEN_RPAREN) {
                    /* catch (Type e) */
                    lexer_next(lexer);
                    { free(cn->catch_type); cn->catch_type = ltng_strdup(first.value); }
                    free(catch_var_src); catch_var_src = ltng_strdup(second.value);
                    has_var = 1;
                } else {
                    free(catch_var_src); catch_var_src = ltng_strdup(first.value);
                    has_var = 1;
                }
            }
            Token rp = lexer_next(lexer);
            if (rp.type != TOKEN_RPAREN) {
                error_state_add(parser_errors, rp.line, rp.col,
                    "Expected ')' after catch variable");
            }
        } else if (token_is_name(t) && t.type != TOKEN_LBRACE) {
            /* catch e { ... } */
            Token var = lexer_next(lexer);
            if (is_ltng_reserved(var.value)) {
                char *msg = _ltng_cfmt("Expected catch variable name, got '%s'", var.value ? var.value : "");
                error_state_add(parser_errors, var.line, var.col, msg ? msg : "Expected catch variable name");
                free(msg);
            } else {
                free(catch_var_src); catch_var_src = ltng_strdup(var.value);
                has_var = 1;
            }
        }

        skip_newlines(lexer);
        Token clb = lexer_next(lexer);
        while (clb.type == TOKEN_NEWLINE) clb = lexer_next(lexer);
        if (clb.type != TOKEN_LBRACE) {
            error_state_add(parser_errors, clb.line, clb.col,
                "Expected '{' after 'catch'");
            skip_to_newline(lexer);
            if (!node->params) node->params = cn; else catch_tail->next = cn;
            catch_tail = cn;
            break;
        }

        Scope *catch_scope = (Scope *)malloc(sizeof(Scope));
        if (!catch_scope) {
            error_state_add(parser_errors, kw.line, kw.col, "Memory allocation failed");
            if (!node->params) node->params = cn; else catch_tail->next = cn;
            catch_tail = cn;
            break;
        }
        scope_init(catch_scope, table, 0);

        if (has_var) {
            char *mangled = mangle_name_alloc(catch_var_src);
            if (ltng_global_let_name_exists(mangled)) {
                error_state_add(parser_errors, cn->line, cn->col, "Cannot redeclare global variable in local scope");
            } else {
                symbol_table_add_in_ex(catch_scope, mangled, TYPE_OBJECT, 1);
                const char *cname = symbol_table_get_cname(catch_scope, mangled);
                { free(cn->name); cn->name = ltng_strdup(cname); }
                { free(cn->for_var); cn->for_var = ltng_strdup(catch_var_src); }
                build_catch_schema(cname);
            }
        }
        free(catch_var_src);

        g_in_catch++;
        cn->body = parse_block(lexer, catch_scope, 0);
        g_in_catch--;
        free(catch_scope);

        if (!node->params) node->params = cn; else catch_tail->next = cn;
        catch_tail = cn;
        skip_newlines(lexer);
    }

    /* Optional else (success) clause. Runs only when the try body completes
       without throwing. Requires a catch clause, and must precede finally. */
    if (lexer_peek(lexer).type == TOKEN_ELSE) {
        Token else_tok = lexer_next(lexer); /* else */
        have_else = 1;
        if (!have_catch) {
            error_state_add(parser_errors, else_tok.line, else_tok.col,
                "'else' in a try construct requires a preceding 'catch' clause");
        }
        skip_newlines(lexer);
        Token elb = lexer_next(lexer);
        while (elb.type == TOKEN_NEWLINE) elb = lexer_next(lexer);
        if (elb.type != TOKEN_LBRACE) {
            error_state_add(parser_errors, elb.line, elb.col,
                "Expected '{' after 'else'");
            skip_to_newline(lexer);
        } else {
            node->else_body = parse_block(lexer, table, 0);
        }
        skip_newlines(lexer);
    }

    if (lexer_peek(lexer).type == TOKEN_FINALLY) {
        lexer_next(lexer); /* finally */
        have_finally = 1;
        skip_newlines(lexer);
        Token flb = lexer_next(lexer);
        while (flb.type == TOKEN_NEWLINE) flb = lexer_next(lexer);
        if (flb.type != TOKEN_LBRACE) {
            error_state_add(parser_errors, flb.line, flb.col,
                "Expected '{' after 'finally'");
            skip_to_newline(lexer);
            node->has_catch = have_catch;
            node->has_else = have_else;
            node->has_finally = have_finally;
            return node;
        }
        node->cases = parse_block(lexer, table, 0);
    }

    if (!have_catch && !have_finally) {
        error_state_add(parser_errors, kw.line, kw.col,
            "'try' requires a 'catch' or 'finally' clause");
    }

    node->has_catch = have_catch;
    node->has_else = have_else;
    node->has_finally = have_finally;
    return node;
}

int ltng_ident_ends_with(const char *s, const char *suffix) {
    size_t ls = strlen(s), lf = strlen(suffix);
    if (lf > ls) return 0;
    return strcmp(s + (ls - lf), suffix) == 0;
}

void parse_throw(Lexer *lexer, SymbolTable *table) {
    Token kw = lexer_next(lexer); /* throw */

    Token next = lexer_peek(lexer);
    if (next.type == TOKEN_NEWLINE || next.type == TOKEN_EOF ||
        next.type == TOKEN_RBRACE) {
        if (g_in_catch <= 0) {
            error_state_add(parser_errors, kw.line, kw.col,
                "bare 'throw' can only be used inside a catch block");
            return;
        }
        ASTNode *node = create_node(NODE_THROW, "", "");
        node->line = kw.line; node->col = kw.col;
        node->is_expr = 0; /* rethrow active exception */
        emit(node);
        return;
    }

    char *type_expr = (char*)malloc(256); if(type_expr) type_expr[0]=0;
    char *msg_expr = (char*)malloc(256); if(msg_expr) msg_expr[0]=0;
    char *exc_obj_cname = NULL;
    SNPRINTF_FULL(type_expr, (int){0}, "\"Error\"");
    msg_expr[0] = '\0';
    VarType mtype = TYPE_STRING;
    int handled = 0;

    if (next.type == TOKEN_IDENT &&
        lexer->current + 1 < lexer->count &&
        lexer->tokens[lexer->current + 1].type == TOKEN_LPAREN) {
        int is_error_fn = (strcmp(next.value, "error") == 0) &&
                          !is_function_name_scoped(table, next.value);
        int is_custom = ltng_ident_ends_with(next.value, "Error") &&
                        !is_function_name_scoped(table, next.value);
        int is_declared_exc = (ltng_exc_type_lookup(next.value) != NULL) &&
                              !is_function_name_scoped(table, next.value);

        if (is_error_fn || is_custom || is_declared_exc) {
            lexer_next(lexer); /* name */
            lexer_next(lexer); /* ( */

            char *first = (char*)malloc(256); int first_cap256 = 256; if(first) first[0]=0;
            VarType ftype = collect_expression(lexer, table, &first, &first_cap256, 1, 1,
                                               NULL, NULL, NULL, NULL);

            if (is_error_fn) {
                Token comma = lexer_next(lexer);
                if (comma.type != TOKEN_COMMA) {
                    error_state_add(parser_errors, comma.line, comma.col,
                        "Expected ',' after error type in error(type, message)");
                    skip_to_newline(lexer);
                    return;
                }
                char *second = (char*)malloc(256); int second_cap256 = 256; if(second) second[0]=0;
                VarType stype = collect_expression(lexer, table, &second, &second_cap256, 1, 0,
                                                   NULL, NULL, NULL, NULL);
                if (ftype != TYPE_STRING && ftype != TYPE_CHAR && ftype != TYPE_OBJECT) {
                    error_state_add(parser_errors, kw.line, kw.col,
                        "error(type, message) requires a string error type");
                }
                SNPRINTF_FULL(type_expr, (int){0}, "%s", first[0] ? first : "\"Error\"");
                SNPRINTF_FULL(msg_expr, (int){0}, "%s", second[0] ? second : "\"\"");
                mtype = stype;
            } else {
                SNPRINTF_FULL(type_expr, (int){0}, "\"%s\"", next.value);
                SNPRINTF_FULL(msg_expr, (int){0}, "%s", first[0] ? first : "\"\"");
                mtype = ftype;
                /* Tolerate and ignore additional custom-error arguments. */
                while (lexer_peek(lexer).type != TOKEN_RPAREN &&
                       lexer_peek(lexer).type != TOKEN_NEWLINE &&
                       lexer_peek(lexer).type != TOKEN_EOF) {
                    lexer_next(lexer);
                }
            }

            Token rp = lexer_next(lexer);
            if (rp.type != TOKEN_RPAREN) {
                error_state_add(parser_errors, rp.line, rp.col,
                    "Expected ')' after throw expression");
                skip_to_newline(lexer);
                return;
            }
            handled = 1;
        }
    }

    /* Preserve boolean literals as "true"/"false" instead of their internal
       numeric representation when they are the entire thrown expression. */
    if (!handled &&
        next.type == TOKEN_IDENT &&
        (strcmp(next.value, "true") == 0 || strcmp(next.value, "false") == 0) &&
        lexer->current + 1 < lexer->count &&
        (lexer->tokens[lexer->current + 1].type == TOKEN_NEWLINE ||
         lexer->tokens[lexer->current + 1].type == TOKEN_EOF ||
         lexer->tokens[lexer->current + 1].type == TOKEN_RBRACE)) {
        lexer_next(lexer);
        SNPRINTF_FULL(msg_expr, (int){0}, "\"%s\"", next.value);
        mtype = TYPE_STRING;
        handled = 1;
    }

    /* throw e where e is a catch/exception object: preserve type and message. */
    if (!handled && next.type == TOKEN_IDENT &&
        lexer->current + 1 < lexer->count &&
        (lexer->tokens[lexer->current + 1].type == TOKEN_NEWLINE ||
         lexer->tokens[lexer->current + 1].type == TOKEN_EOF ||
         lexer->tokens[lexer->current + 1].type == TOKEN_RBRACE)) {
        char *_em = mangle_name_alloc(next.value);
        if (symbol_table_has(table, _em) && symbol_table_get(table, _em) == TYPE_OBJECT) {
            const char *_ec = symbol_table_get_cname(table, _em);
            ObjSchema *_es = obj_lookup(_ec);
            int _has_type = 0, _has_msg = 0;
            if (_es) {
                for (int _i = 0; _i < _es->count; _i++) {
                    if (strcmp(_es->fields[_i].name, "type") == 0) _has_type = 1;
                    if (strcmp(_es->fields[_i].name, "message") == 0) _has_msg = 1;
                }
            }
            if (_has_type && _has_msg) {
                lexer_next(lexer); /* consume ident */
                char *_tf = obj_resolve_field_alloc(_ec, "type");
                char *_mf = obj_resolve_field_alloc(_ec, "message");
                SNPRINTF_FULL(type_expr, (int){0}, "%s", _tf);
                SNPRINTF_FULL(msg_expr, (int){0}, "%s", _mf);
                mtype = TYPE_STRING;
                handled = 2; /* exc rethrow */
                exc_obj_cname = ltng_strdup(_ec);
                free(_tf); free(_mf);
            }
        }
        free(_em);
    }

    /* throw { type: "...", message: "...", ... } object literal */
    if (!handled && next.type == TOKEN_LBRACE) {
        lexer_next(lexer); /* consume { */
        static int _throw_obj_counter = 0;
        char *temp_mangled = _ltng_cfmt("__throw_obj_%d", _throw_obj_counter++);
        symbol_table_add(table, temp_mangled, TYPE_OBJECT);
        parse_object_literal(lexer, table, temp_mangled, 0, 0);
        ObjSchema *_ts = obj_lookup(temp_mangled);
        int _has_type = 0, _has_msg = 0;
        if (_ts) {
            for (int _i = 0; _i < _ts->count; _i++) {
                if (strcmp(_ts->fields[_i].name, "type") == 0) _has_type = 1;
                if (strcmp(_ts->fields[_i].name, "message") == 0) _has_msg = 1;
            }
        }
        if (_has_type && _has_msg) {
            char *_tf = obj_resolve_field_alloc(temp_mangled, "type");
            char *_mf = obj_resolve_field_alloc(temp_mangled, "message");
            SNPRINTF_FULL(type_expr, (int){0}, "%s", _tf);
            SNPRINTF_FULL(msg_expr, (int){0}, "%s", _mf);
            mtype = TYPE_STRING;
            handled = 2;
            exc_obj_cname = ltng_strdup(temp_mangled);
            free(_tf); free(_mf);
        } else {
            /* Object without type/message: throw as value with Error type */
            SNPRINTF_FULL(type_expr, (int){0}, "\"Error\"");
            SNPRINTF_FULL(msg_expr, (int){0}, "%s", temp_mangled);
            mtype = TYPE_OBJECT;
            handled = 1;
        }
        free(temp_mangled);
    }

    if (!handled) {
        int msg_expr_cap256 = 256; mtype = collect_expression(lexer, table, &msg_expr, &msg_expr_cap256, 0, 0,
                                   NULL, NULL, NULL, NULL);
    }

    if (msg_expr[0] == '\0') {
        error_state_add(parser_errors, kw.line, kw.col,
            "Expected expression after 'throw'");
        skip_to_newline(lexer);
        return;
    }

    ASTNode *node = create_node(NODE_THROW, type_expr, msg_expr);
    node->line = kw.line; node->col = kw.col;
    node->is_expr = 1;
    node->var_type = mtype;
    if (handled == 2 && exc_obj_cname) {
        node->is_exc_rethrow = 1;
        { free(node->for_var); node->for_var = ltng_strdup(exc_obj_cname); }
        ObjSchema *_tes = obj_lookup(exc_obj_cname);
        if (_tes) {
            for (int _ti = 0; _ti < _tes->count; _ti++) {
                const char *_tn = _tes->fields[_ti].name;
                if (strcmp(_tn,"type")==0||strcmp(_tn,"message")==0||strcmp(_tn,"value")==0||
                    strcmp(_tn,"trace")==0||strcmp(_tn,"stack")==0||strcmp(_tn,"line")==0||
                    strcmp(_tn,"column")==0||strcmp(_tn,"function")==0) continue;
                ltng_exc_extra_register(_tn, _tes->fields[_ti].type);
            }
        }
    }
    free(exc_obj_cname);
    emit(node);
}




/* Try to parse a function call as a complete argument (boundary: comma or rparen at depth 0).
   Returns 1 on success (cexpr filled with raw "F(_ltng_retbuf(),...)" call), lexer consumed past call.
   Returns 0 if not a sole call arg (lexer restored). Sets *out_type to call result type when non-NULL. */
int try_parse_call_arg(Lexer *lexer, SymbolTable *table, char **cexpr, int *cexpr_cap, VarType *out_type) {
    Token first = lexer_peek(lexer);
    if (first.type != TOKEN_IDENT || !is_callable_ident(table, first.value)) return 0;
    int saved = lexer->current;
    Token fname = lexer_next(lexer);
    if (lexer_peek(lexer).type != TOKEN_LPAREN) { lexer->current = saved; return 0; }
    lexer_next(lexer); /* consume ( */
    ASTNode *call = parse_call_node(lexer, table, fname.value, fname.line, fname.col, NULL);
    if (call->is_base_assign) {
        /* Value-consumed call-arg context: keep receiver intact, use return value */
        call->is_base_assign = 0;
    }
    Token after = lexer_peek(lexer);
    if (after.type != TOKEN_COMMA && after.type != TOKEN_RPAREN) {
        lexer->current = saved;
        return 0;
    }
    build_call_cexpr(call, cexpr, cexpr_cap, table);
    if (out_type) *out_type = infer_call_result_type(call);
    return 1;
}

/* Find a lifted function node by its C (mangled) name. */
ASTNode *find_function_node_by_cname(const char *cname) {
    if (!g_program_ref) return NULL;
    for (ASTNode *fn = g_program_ref->functions; fn; fn = fn->next) {
        if (strcmp(fn->name, cname) == 0) return fn;
    }
    return NULL;
}

/* Return 1 if the function's first parameter is named "base".
   Such functions are "receiver" functions: called via UFCS as
   receiver.method(args), and the return value is written back to receiver. */
int function_first_param_is_base(const char *cname) {
    ASTNode *fn = find_function_node_by_cname(cname);
    if (!fn || !fn->params) return 0;
    return strcmp(fn->params->for_var, "base") == 0;
}

/* Find a function AST node by its short source name (fn->for_var) or mangled C name. */
ASTNode *find_function_ast_by_name(const char *name) {
    if (!g_program_ref) return NULL;
    for (ASTNode *fn = g_program_ref->functions; fn; fn = fn->next) {
        if (strcmp(fn->for_var, name) == 0 || strcmp(fn->name, name) == 0) return fn;
    }
    return NULL;
}

/* Resolve named function reference info (cname and param count). Falls back to
   scope/global function registration when AST node is not yet linked (e.g.
   self-reference inside function body during parsing). Returns 1 on success. */
int resolve_func_ref_info(SymbolTable *table, const char *name, char **out_cname, int *out_pc) {
    ASTNode *fndef = find_function_ast_by_name(name);
    if (fndef) {
        if (out_cname) *out_cname = ltng_strdup(fndef->name);
        if (out_pc) {
            int pc = 0;
            for (ASTNode *p = fndef->params; p; p = p->next) pc++;
            *out_pc = pc;
        }
        return 1;
    }
    char *cname = resolve_func_name(table, name);
    if (!cname) return 0;
    if (out_pc) {
        int pc = -1;
        for (int i = 0; i < g_func_count; i++) {
            if (strcmp(g_funcs[i].name, cname) == 0) { pc = g_funcs[i].param_count; break; }
        }
        *out_pc = pc;
    }
    if (out_cname) *out_cname = cname;
    else free(cname);
    return 1;
}

int is_string_literal_return(ASTNode *ret) {
    if (!ret || ret->var_type != TYPE_STRING) return 0;
    const char *v = ret->value;
    while (*v == ' ' || *v == '\t') v++;
    return v[0] == '"';
}

int var_types_return_compatible_nodes(ASTNode *a, ASTNode *b) {
    if (!a || !b) return 1;
    VarType ta = a->var_type, tb = b->var_type;
    if (ta == tb) return 1;
    if (ta == TYPE_NULL || tb == TYPE_NULL) return 1; /* dynamic unknown: runtime-inferred dtype */
    if ((ta == TYPE_INT || ta == TYPE_FLOAT || ta == TYPE_NUM) && (tb == TYPE_INT || tb == TYPE_FLOAT || tb == TYPE_NUM)) return 1;
    /* Variable pass-through returns are represented as TYPE_STRING in current implementation;
       treat them as compatible unless clearly conflicting string literals. */
    int a_lit = is_string_literal_return(a);
    int b_lit = is_string_literal_return(b);
    if (ta == TYPE_STRING && !a_lit) return 1;
    if (tb == TYPE_STRING && !b_lit) return 1;
    /* both string literals or string-literal vs non-string - incompatible */
    return 0;
}

void collect_return_nodes(ASTNode *node, ASTNode **nodes, int *count, int max) {
    if (!node || *count >= max) return;
    if (node->type == NODE_RETURN) {
        nodes[(*count)++] = node;
        return;
    }
    collect_return_nodes(node->body, nodes, count, max);
    collect_return_nodes(node->orelse, nodes, count, max);
    collect_return_nodes(node->else_body, nodes, count, max);
    collect_return_nodes(node->cases, nodes, count, max);
    collect_return_nodes(node->params, nodes, count, max);
    collect_return_nodes(node->next, nodes, count, max);
}

/* Conservative control-flow check: does this statement list always return
   (or throw) before falling through? Loops are treated as possibly not
   executing, which is the safe answer for diagnostics. */
int stmt_always_exits(ASTNode *node);

int block_always_exits(ASTNode *block) {
    for (ASTNode *s = block; s; s = s->next) {
        if (stmt_always_exits(s)) return 1;
    }
    return 0;
}

int stmt_always_exits(ASTNode *node) {
    if (!node) return 0;
    switch (node->type) {
        case NODE_RETURN:
        case NODE_THROW:
        case NODE_EXIT:
            return 1;
        case NODE_BLOCK:
            return block_always_exits(node->body);
        case NODE_IF:
            if (!node->orelse) return 0;
            if (!block_always_exits(node->body)) return 0;
            if (node->orelse->type == NODE_IF) return stmt_always_exits(node->orelse);
            return block_always_exits(node->orelse->body);
        case NODE_SWITCH: {
            /* A switch only guarantees exit when it has a default case. */
            int has_default = 0;
            for (ASTNode *c = node->cases; c; c = c->next) {
                if (c->is_default) { has_default = 1; break; }
            }
            if (!has_default) return 0;
            for (ASTNode *c = node->cases; c; c = c->next) {
                if (!block_always_exits(c->body)) return 0;
            }
            return 1;
        }
        case NODE_TRY:
            /* finally with guaranteed exit overrides everything */
            if (node->has_finally && node->cases && block_always_exits(node->cases))
                return 1;
            /* try always exits and catch (if present) always exits => always exits.
               Normal completion cannot occur if try always exits, so else is irrelevant. */
            if (block_always_exits(node->body)) {
                if (!node->has_catch) return 1;
                if (node->params) {
                    int all = 1;
                    for (ASTNode *c = node->params; c; c = c->next) {
                        if (!block_always_exits(c->body)) { all = 0; break; }
                    }
                    if (all) return 1;
                } else if (node->orelse && block_always_exits(node->orelse)) return 1;
            }
            return 0;
        default:
            return 0;
    }
}

int return_type_matches_annotation(ASTNode *ret, VarType want, SymbolTable *table) {    if (!ret) return 1;
    if (ret->value[0] == '\0' && !ret->is_expr) return want == TYPE_VOID;
    if (want == TYPE_VOID) return 0;
    if (ret->fs_sl >= 1000) {
        VarType ct = (VarType)(ret->fs_sl - 1000);
        if (ct == want) return 1;
        if ((ct == TYPE_INT || ct == TYPE_FLOAT || ct == TYPE_NUM) && (want == TYPE_INT || want == TYPE_FLOAT || want == TYPE_NUM)) return 1;
        if (want == TYPE_STRING && (ct == TYPE_CHAR || ct == TYPE_STRING || ct == TYPE_BOOL || ct == TYPE_INT || ct == TYPE_FLOAT || ct == TYPE_NUM)) return 1;
        if (want == TYPE_CHAR && (ct == TYPE_CHAR || ct == TYPE_STRING)) return 1;
        if (want == TYPE_BOOL && (ct == TYPE_BOOL || ct == TYPE_INT)) return 1;
    }
    /* Pass-through variables and call results are represented as strings at
       runtime; only reject clearly conflicting literal returns. For variables
       with known locked types, enforce compatibility. */
    if (ret->is_variable) {
        if (table && ret->value && ret->value[0]) {
            VarType svt = symbol_table_get(table, ret->value);
            int slocked = symbol_table_get_locked(table, ret->value);
            /* Only reject when type is provably fixed (locked or non-dynamic) */
            if (slocked && svt != TYPE_NULL) {
                if (svt == want) return 1;
                if ((svt == TYPE_INT || svt == TYPE_FLOAT || svt == TYPE_NUM) && (want == TYPE_INT || want == TYPE_FLOAT || want == TYPE_NUM)) return 1;
                if (want == TYPE_STRING && (svt == TYPE_CHAR || svt == TYPE_STRING || svt == TYPE_BOOL || svt == TYPE_INT || svt == TYPE_FLOAT || svt == TYPE_NUM)) return 1;
                if (want == TYPE_CHAR && (svt == TYPE_CHAR || svt == TYPE_STRING)) return 1;
                if (want == TYPE_BOOL && (svt == TYPE_BOOL || svt == TYPE_INT)) return 1;
                if (svt == TYPE_BOOL && (want == TYPE_INT || want == TYPE_FLOAT || want == TYPE_NUM)) return 0;
                /* clear mismatch for locked known type */
                if (svt != want) return 0;
            }
        }
        return 1;
    }
    if (ret->value[0] == '(' || strstr(ret->value, "_ltng_") != NULL) {
        if (ret->var_type == want) return 1;
        if ((ret->var_type == TYPE_INT || ret->var_type == TYPE_FLOAT || ret->var_type == TYPE_NUM) && (want == TYPE_INT || want == TYPE_FLOAT || want == TYPE_NUM)) return 1;
        if (want == TYPE_STRING && (ret->var_type == TYPE_CHAR || ret->var_type == TYPE_STRING || ret->var_type == TYPE_BOOL || ret->var_type == TYPE_INT || ret->var_type == TYPE_FLOAT || ret->var_type == TYPE_NUM)) return 1;
        if (want == TYPE_BOOL && (ret->var_type == TYPE_BOOL || ret->var_type == TYPE_INT)) return 1;
        if (want == TYPE_CHAR && (ret->var_type == TYPE_CHAR || ret->var_type == TYPE_STRING)) return 1;
        return 1;
    }

    const char *v = ret->value;
    while (*v == ' ' || *v == '\t') v++;
    if (*v == '\0') return want == TYPE_VOID;

    VarType got;
    if (*v == '"') {
        got = TYPE_STRING;
    } else if (*v == '\'') {
        got = TYPE_CHAR;
    } else if (strcmp(v, "true") == 0 || strcmp(v, "false") == 0 ||
               strcmp(v, "t") == 0 || strcmp(v, "f") == 0) {
        got = TYPE_BOOL;
    } else {
        int dot = 0, numeric = 1;
        const char *p = v;
        if (*p == '-' || *p == '+') p++;
        if (!*p) numeric = 0;
        for (; *p; p++) {
            if (*p == '.') { dot = 1; continue; }
            if (*p < '0' || *p > '9') { numeric = 0; break; }
        }
        if (!numeric) {
            /* Non-literal expressions: trust semantic type when available */
            if (ret->var_type == want) return 1;
            if ((ret->var_type == TYPE_INT || ret->var_type == TYPE_FLOAT || ret->var_type == TYPE_NUM) && (want == TYPE_INT || want == TYPE_FLOAT || want == TYPE_NUM)) return 1;
            if (want == TYPE_STRING && (ret->var_type == TYPE_CHAR || ret->var_type == TYPE_STRING || ret->var_type == TYPE_BOOL)) return 1;
            if (want == TYPE_BOOL && (ret->var_type == TYPE_BOOL || ret->var_type == TYPE_INT)) return 1;
            return 1;
        }
        got = dot ? TYPE_FLOAT : TYPE_INT;
    }

    /* Prefer semantic expression type when it is specific (e.g. toint/tofloat conversions emit quoted strings) */
    if (ret->var_type == want) return 1;
    if ((ret->var_type == TYPE_INT || ret->var_type == TYPE_FLOAT || ret->var_type == TYPE_NUM) && (want == TYPE_INT || want == TYPE_FLOAT || want == TYPE_NUM)) return 1;
    if (want == TYPE_BOOL && ret->var_type == TYPE_BOOL) return 1;
    if (want == TYPE_CHAR && ret->var_type == TYPE_CHAR) return 1;
    if (ret->var_type == TYPE_BOOL && (want == TYPE_INT || want == TYPE_FLOAT || want == TYPE_NUM)) return 0;

    if (got == want) return 1;
    if ((got == TYPE_INT || got == TYPE_FLOAT || got == TYPE_NUM) &&
        (want == TYPE_INT || want == TYPE_FLOAT || want == TYPE_NUM)) return 1;
    if (want == TYPE_CHAR && (got == TYPE_STRING || got == TYPE_CHAR)) return 1;
    if (want == TYPE_STRING && got == TYPE_CHAR) return 1;
    if (want == TYPE_BOOL && (got == TYPE_INT || got == TYPE_BOOL)) return 1;
    /* Reject clear mismatches like returning string literal from int function */
    if ((want == TYPE_INT || want == TYPE_FLOAT || want == TYPE_NUM) && got == TYPE_STRING && ret->var_type == TYPE_STRING) return 0;
    if (want == TYPE_BOOL && got == TYPE_STRING && ret->var_type == TYPE_STRING) return 0;
    return 0;
}

void validate_function_return_types(ASTNode *fn, SymbolTable *table) {
    if (!fn) return;
    ASTNode *nodes[64];
    int count = 0;
    collect_return_nodes(fn->body, nodes, &count, 64);

    if (fn->has_return_type) {
        if (fn->return_type == TYPE_VOID) {
            for (int i = 0; i < count; i++) {
                if (!(nodes[i]->value[0] == '\0' && !nodes[i]->is_expr)) {
                    char *msg = _ltng_cfmt("Void function '%s' cannot return a value", fn->for_var[0] ? fn->for_var : fn->name);
                    error_state_add(parser_errors, nodes[i]->line, nodes[i]->col, msg ? msg : "");
                    free(msg);
                    return;
                }
            }
            return;
        }
        if (count == 0) {
            char *msg = _ltng_cfmt("Function '%s' is declared to return '%s' but has no return statement", fn->for_var[0] ? fn->for_var : fn->name, type_name_str(fn->return_type));
            error_state_add(parser_errors, fn->line, fn->col, msg ? msg : "");
            free(msg);
            return;
        }
        for (int i = 0; i < count; i++) {
            if (!return_type_matches_annotation(nodes[i], fn->return_type, table)) {
                char *msg = _ltng_cfmt("Return type mismatch in function '%s': expected '%s'", fn->for_var[0] ? fn->for_var : fn->name, type_name_str(fn->return_type));
                error_state_add(parser_errors, nodes[i]->line, nodes[i]->col, msg ? msg : "");
                free(msg);
                return;
            }
        }
        if (!block_always_exits(fn->body)) {
            char *msg = _ltng_cfmt("Function '%s' may not return a value on all control paths", fn->for_var[0] ? fn->for_var : fn->name);
            error_state_add(parser_errors, fn->line, fn->col, msg ? msg : "");
            free(msg);
        }
        return;
    }

    if (count <= 1) return;
    for (int i = 1; i < count; i++) {
        if (!var_types_return_compatible_nodes(nodes[0], nodes[i])) {
            char *msg = _ltng_cfmt("Inconsistent return types in function '%s'", fn->for_var[0] ? fn->for_var : fn->name);
            error_state_add(parser_errors, fn->line, fn->col, msg ? msg : "");
            free(msg);
            return;
        }
        /* also ensure pairwise consistency against accumulated base? first vs all is enough if compat is transitive in this model */
    }
}

/* Recursively scan an AST subtree for NODE_RETURN nodes and determine the
   dominant return type. Sets *has_return when any return statement is found. */
VarType analyze_function_returns(ASTNode *node, int *has_return) {
    if (!node) return TYPE_VOID;

    if (node->type == NODE_RETURN) {
        *has_return = 1;
        return node->var_type;
    }

    VarType result = TYPE_VOID;
    int have_type = 0;
    VarType child;

    ASTNode *kids[6] = { node->body, node->orelse, node->cases, node->else_body, node->params, node->next };
    for (int k = 0; k < 6; k++) {
        int child_has_return = 0;
        child = analyze_function_returns(kids[k], &child_has_return);
        if (child_has_return) {
            *has_return = 1;
            if (!have_type) { result = child; have_type = 1; }
            else if (result == child) { /* same */ }
            else if (result == TYPE_NULL) { result = child; }
            else if (child == TYPE_NULL) { /* keep concrete */ }
            else if ((result == TYPE_INT || result == TYPE_FLOAT || result == TYPE_NUM) &&
                     (child == TYPE_INT || child == TYPE_FLOAT || child == TYPE_NUM)) {
                if (result == TYPE_NUM || child == TYPE_NUM) result = TYPE_NUM;
                else result = (result == TYPE_FLOAT || child == TYPE_FLOAT) ? TYPE_FLOAT : TYPE_INT;
            } else if ((result == TYPE_STRING || result == TYPE_CHAR) &&
                       (child == TYPE_STRING || child == TYPE_CHAR)) {
                result = TYPE_STRING;
            } else {
                /* Mixed/incompatible (e.g. value vs bare/void, or object vs int). */
                result = TYPE_STRING;
            }
        }
    }
    return result;
}

/* Check if a function body is a simple pass-through of a single parameter.
   Returns the parameter index (>=0) if all return statements in the body
   pass through the same parameter with no other value returns; returns -1 otherwise.
   Bare returns (no value) or mixed returns disqualify. */
int analyze_function_passthrough(ASTNode *node, int *pt_param, int *saw_return, int *disqualified) {
    if (!node || *disqualified) return *pt_param;
    if (node->type == NODE_RETURN) {
        *saw_return = 1;
        if (node->passthrough_param >= 0) {
            if (*pt_param == -2) *pt_param = node->passthrough_param; /* first */
            else if (*pt_param != node->passthrough_param) *disqualified = 1;
        } else {
            /* value return that is not a simple param pass-through, or bare return */
            *disqualified = 1;
        }
        return *pt_param;
    }
    ASTNode *kids[5] = { node->body, node->orelse, node->cases, node->else_body, node->next };
    for (int k = 0; k < 5; k++) {
        analyze_function_passthrough(kids[k], pt_param, saw_return, disqualified);
        if (*disqualified) return -1;
    }
    return *pt_param;
}

int get_function_passthrough_param(const char *fname) {
    /* Check FuncInfo cache first */
    FuncInfo *fi = find_funcinfo_by_cname(fname);
    if (!fi) {
        for (int i = 0; i < g_func_count; i++) {
            if (strcmp(g_funcs[i].src, fname) == 0) { fi = &g_funcs[i]; break; }
        }
    }
    /* -1 means unknown/not-passthrough in cache; we need to distinguish "not checked"
       from "checked, not passthrough". Use -2 in a local check? Easier to just compute
       when we have the function node. But cache positive results in FuncInfo. */
    if (fi && fi->passthrough_param >= 0) return fi->passthrough_param;

    ASTNode *fn = find_function_node_by_cname(fname);
    if (!fn) fn = find_function_ast_by_name(fname);
    if (!fn) return -1;
    if (fn->has_return_type) return -1; /* explicit annotation takes precedence */

    int pt = -2; /* sentinel: no returns seen yet */
    int saw = 0, disq = 0;
    analyze_function_passthrough(fn->body, &pt, &saw, &disq);
    if (disq || !saw || pt < 0) return -1;
    if (fi) fi->passthrough_param = pt;
    /* also cache on src-name match */
    if (!fi) {
        for (int i = 0; i < g_func_count; i++) {
            if (strcmp(g_funcs[i].src, fname) == 0) { g_funcs[i].passthrough_param = pt; break; }
        }
    }
    return pt;
}

/* Infer the effective return type of a user-defined function. For annotated
   functions returns the annotation; otherwise analyzes return statements.
   If no return statements are present, returns TYPE_VOID.
   Returns TYPE_NULL when the function/return type is unknown (e.g. self-recursive
   call during body parsing before the node is linked) so callers can apply
   legacy numeric behavior instead of treating it as a string return. */
VarType infer_function_return_type(const char *fname) {
    ASTNode *fn = find_function_node_by_cname(fname);
    if (!fn) fn = find_function_ast_by_name(fname);
    if (fn) {
        if (fn->has_return_type) return fn->return_type;
        int has_return = 0;
        VarType rt = analyze_function_returns(fn->body, &has_return);
        if (!has_return) return TYPE_VOID;
        return rt;
    }
    /* Fall back to prescanned signatures */
    FuncInfo *fi = find_funcinfo_by_cname(fname);
    if (!fi) {
        for (int i = 0; i < g_func_count; i++) {
            if (strcmp(g_funcs[i].src, fname) == 0) { fi = &g_funcs[i]; break; }
        }
    }
    if (fi && fi->has_return_type) return fi->return_type;
    /* Unknown target: preserve legacy numeric behavior */
    return TYPE_NULL;
}

int function_returns_string(const char *fname) {
    ASTNode *fn = find_function_node_by_cname(fname);
    if (!fn) fn = find_function_ast_by_name(fname);
    if (fn) {
        if (fn->has_return_type) return fn->return_type == TYPE_STRING;
        int has_return = 0;
        VarType rt = analyze_function_returns(fn->body, &has_return);
        return rt == TYPE_STRING;
    }
    /* Fall back to the prescanned signatures (for forward references whose
       bodies have not been parsed yet). */
    FuncInfo *fi = find_funcinfo_by_cname(fname);
    if (!fi) {
        for (int i = 0; i < g_func_count; i++) {
            if (strcmp(g_funcs[i].src, fname) == 0) { fi = &g_funcs[i]; break; }
        }
    }
    if (fi && fi->has_return_type) return fi->return_type == TYPE_STRING;
    /* Unknown target: preserve legacy numeric behavior. */
    return 0;
}

/* Find a function binding in a non-root (local/nested) scope. Top-level
   functions are resolved through the global signature registry so overloads
   can be selected by arity. */
int find_local_func_binding(SymbolTable *table, const char *src, char **out) {
    for (Scope *s = table; s && s->parent; s = s->parent) {
        for (int i = 0; i < s->func_count; i++) {
            if (strcmp(s->funcs[i].src, src) == 0) {
                if (out) *out = ltng_strdup(s->funcs[i].cname);
                return 1;
            }
        }
    }
    return 0;
}

/* Re-evaluate a default expression captured by the signature pre-scan. Used
   when a call appears before the function body has been parsed. Errors are
   suppressed; on failure the expression falls back to an empty string. */
void eval_default_tokens(Lexer *lexer, SymbolTable *table, int start, int end,
                                char **out, int *out_cap, VarType *out_type) {
    if (*out) (*out)[0] = '\0';
    if (out_type) *out_type = TYPE_STRING;
    if (start < 0 || end <= start || end > lexer->count) {
        { if(*out_cap<3){char*_n=realloc(*out,3);if(_n){*out=_n;*out_cap=3;}} (*out)[0]='"';(*out)[1]='"';(*out)[2]=0; return; }
    }
    int n = end - start;
    Lexer tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.token_capacity = n + 8;
    tmp.tokens = (Token *)calloc((size_t)tmp.token_capacity, sizeof(Token));
    if (!tmp.tokens) { if(*out_cap<3){char*_n=realloc(*out,3);if(_n){*out=_n;*out_cap=3;}} (*out)[0]='"';(*out)[1]='"';(*out)[2]=0; return; }
    for (int i = 0; i < n; i++) tmp.tokens[i] = lexer->tokens[start + i];
    for (int i = n; i < tmp.token_capacity; i++) {
        tmp.tokens[i].type = TOKEN_EOF;
        { free(tmp.tokens[i].value); tmp.tokens[i].value = ltng_strdup(""); }
        tmp.tokens[i].line = n > 0 ? tmp.tokens[n - 1].line : 1;
        tmp.tokens[i].col = 1;
    }
    tmp.count = tmp.token_capacity;
    tmp.current = 0;
    ErrorState scratch;
    memset(&scratch, 0, sizeof(scratch));
    ErrorState *saved = parser_errors;
    parser_errors = &scratch;
    VarType t = collect_expression(&tmp, table, out, out_cap, 1, 1, NULL, NULL, NULL, NULL);
    parser_errors = saved;
    if (scratch.count > 0) {
        { if(*out_cap<3){char*_n=realloc(*out,3);if(_n){*out=_n;*out_cap=3;}} (*out)[0]='"';(*out)[1]='"';(*out)[2]=0; t = TYPE_STRING; }
    }
    if (out_type) *out_type = t;
    free(tmp.tokens);
}

/* Select the overload of 'src' that best matches the supplied arguments.
   Returns NULL when no candidate matches. *group_count receives the number of
   top-level candidates with this name. */
FuncInfo *resolve_overload(const char *src, ASTNode *args, int line, int col,
                                  int *group_count) {
    int positional = 0;
    for (ASTNode *a = args; a; a = a->next) {
        if (!a->for_var[0]) positional++;
    }
    *group_count = 0;
    FuncInfo *best = NULL;
    int best_variadic = 2, best_defaults = 1 << 30, best_exact = -1;
    int ambiguous = 0;
    for (int i = 0; i < g_func_count; i++) {
        FuncInfo *fi = &g_funcs[i];
        if (!fi->top_level || strcmp(fi->src, src) != 0) continue;
        (*group_count)++;

        int pcnt = fi->param_count > 0 ? fi->param_count : 0;
        int *provided = pcnt ? (int*)calloc((size_t)pcnt, sizeof(int)) : NULL;
        int ok = 1;
        for (ASTNode *a = args; a && ok; a = a->next) {
            if (!a->for_var[0]) continue;
            int found = -1;
            for (int p = 0; p < pcnt; p++) {
                if (fi->param_names[p] && strcmp(fi->param_names[p], a->for_var) == 0) { found = p; break; }
            }
            if (found < 0) { ok = 0; break; }
            if (provided[found]) { ok = 0; break; }
            provided[found] = 1;
        }
        if (!ok) { free(provided); continue; }

        int pos = positional;
        int used_defaults = 0;
        for (int p = 0; p < pcnt; p++) {
            if (provided[p]) continue;
            if (pos > 0) { pos--; provided[p] = 1; }
            else if (fi->has_default && fi->has_default[p]) { used_defaults++; }
            else { ok = 0; break; }
        }
        if (!ok) { free(provided); continue; }
        int rest_used = 0;
        if (pos > 0) {
            if (fi->is_variadic) rest_used = 1;
            else { ok = 0; }
        }
        if (!ok) { free(provided); continue; }

        int sv = fi->is_variadic ? 1 : 0;
        int exact = (used_defaults == 0 && !rest_used) ? 1 : 0;
        if (!best ||
            sv < best_variadic ||
            (sv == best_variadic && used_defaults < best_defaults) ||
            (sv == best_variadic && used_defaults == best_defaults && exact > best_exact)) {
            best = fi;
            best_variadic = sv;
            best_defaults = used_defaults;
            best_exact = exact;
            ambiguous = 0;
        } else if (sv == best_variadic && used_defaults == best_defaults && exact == best_exact) {
            if (best && !(fi->param_count == best->param_count &&
                          fi->required_count == best->required_count &&
                          fi->is_variadic == best->is_variadic)) {
                ambiguous = 1;
            }
        }
        free(provided);
    }
    if (best && ambiguous) {
        char *msg = _ltng_cfmt("Ambiguous call to overloaded function '%s'", src);
        error_state_add(parser_errors, line, col, msg ? msg : "");
        free(msg);
    }
    return best;
}

/* Expand supplied arguments to a full positional list for the chosen function,
   filling defaults and splitting extra positional arguments into the variadic
   rest list. Works with a parsed AST (fn_def) or a pre-scanned signature (fi). */
ASTNode *expand_call_args(Lexer *lexer, SymbolTable *table, FuncInfo *fi,
                                 ASTNode *fn_def, ASTNode *args, const char *fname,
                                 int line, int col, ASTNode **out_rest) {
    *out_rest = NULL;
    int pc = 0;
    int is_variadic = 0;
    if (fn_def) {
        for (ASTNode *p = fn_def->params; p; p = p->next) pc++;
        is_variadic = fn_def->is_variadic;
    } else if (fi) {
        pc = fi->param_count;
        is_variadic = fi->is_variadic;
    }
    if (pc < 0) pc = 0;

    ASTNode **param_node = pc ? (ASTNode**)calloc((size_t)pc, sizeof(ASTNode*)) : NULL;
    ASTNode **chosen = pc ? (ASTNode**)calloc((size_t)pc, sizeof(ASTNode*)) : NULL;
    int *provided = pc ? (int*)calloc((size_t)pc, sizeof(int)) : NULL;
    ASTNode *pn = fn_def ? fn_def->params : NULL;
    for (int p = 0; p < pc; p++) {
        param_node[p] = pn;
        if (pn) pn = pn->next;
    }

    for (ASTNode *a = args; a; a = a->next) {
        if (!a->for_var[0]) continue;
        int found = -1;
        for (int p = 0; p < pc; p++) {
            const char *pname = param_node[p] ? param_node[p]->for_var :
                                (fi && fi->param_names && p < fi->param_count && fi->param_names[p] ? fi->param_names[p] : "");
            if (pname && pname[0] && strcmp(pname, a->for_var) == 0) { found = p; break; }
        }
        if (found < 0) {
            char *msg = _ltng_cfmt("Unknown argument '%s' in call to '%s'", a->for_var, fname);
            error_state_add(parser_errors, line, col, msg ? msg : "");
            free(msg);
        } else if (provided[found]) {
            char *msg = _ltng_cfmt("Duplicate argument '%s' in call to '%s'", a->for_var, fname);
            error_state_add(parser_errors, line, col, msg ? msg : "");
            free(msg);
        } else {
            provided[found] = 1;
            chosen[found] = a;
        }
    }

    int pos_n = 0;
    for (ASTNode *a = args; a; a = a->next) if (!a->for_var[0]) pos_n++;
    ASTNode **pos = pos_n ? (ASTNode**)malloc((size_t)pos_n * sizeof(ASTNode*)) : NULL;
    int pos_i = 0;
    for (ASTNode *a = args; a; a = a->next) {
        if (a->for_var[0]) continue;
        if (pos_i < pos_n) pos[pos_i++] = a;
    }
    pos_i = 0;

    ASTNode *eff = NULL, *efflast = NULL;
    for (int p = 0; p < pc; p++) {
        ASTNode *outn = chosen[p];
        if (!outn) {
            if (pos_i < pos_n) {
                outn = pos[pos_i++];
            } else {
                int hasdef = param_node[p] ? param_node[p]->has_default :
                             (fi && fi->has_default && p < fi->param_count ? fi->has_default[p] : 0);
                if (hasdef) {
                    outn = create_node(NODE_PARAM, "", "");
                    outn->is_expr = 1;
                    outn->has_default = 1;
                    if (param_node[p]) {
                        { char *_s = _ltng_cfmt("%s", param_node[p]->value); free(outn->value); outn->value = _s ? _s : ltng_strdup(""); }
                        outn->var_type = param_node[p]->var_type;
                    } else {
                        char *defexpr = (char*)malloc(256); if(defexpr) defexpr[0]=0;
                        int defexpr_cap = 256;
                        VarType dvt = TYPE_STRING;
                        eval_default_tokens(lexer, table, fi->def_start[p], fi->def_end[p],
                                            &defexpr, &defexpr_cap, &dvt);
                        { char *_s = _ltng_cfmt("%s", defexpr); free(outn->value); outn->value = _s ? _s : ltng_strdup(""); }
                        outn->var_type = dvt;
                    }
                } else {
                    const char *pname = param_node[p] ? param_node[p]->for_var : (fi && fi->param_names && p < fi->param_count && fi->param_names[p] ? fi->param_names[p] : "?");
                    char *msg = _ltng_cfmt("Missing required argument '%s' in call to '%s'", pname, fname);
                    error_state_add(parser_errors, line, col, msg ? msg : "");
                    free(msg);
                    outn = create_node(NODE_PARAM, "", "\"\"");
                    outn->var_type = TYPE_STRING;
                    outn->is_expr = 1;
                }
            }
        }
        outn->next = NULL;
        if (!eff) eff = efflast = outn;
        else { efflast->next = outn; efflast = outn; }
    }

    if (pos_i < pos_n) {
        if (is_variadic) {
            ASTNode *rest = NULL, *rlast = NULL;
            for (; pos_i < pos_n; pos_i++) {
                ASTNode *rn = pos[pos_i];
                rn->next = NULL;
                if (!rest) rest = rlast = rn;
                else { rlast->next = rn; rlast = rn; }
            }
            *out_rest = rest;
        } else {
            char *msg = _ltng_cfmt("Too many arguments in call to '%s'", fname);
            error_state_add(parser_errors, line, col, msg ? msg : "");
            free(msg);
        }
    }
    free(param_node);
    free(chosen);
    free(provided);
    free(pos);
    return eff;
}

ASTNode *parse_call_node(Lexer *lexer, SymbolTable *table, const char *fname_tok_val, int line, int col, ASTNode *first_arg) {
    /* assumes fname IDENT consumed, '(' consumed */
    ASTNode *call = create_node(NODE_CALL, "", "");
    call->line = line;
    call->col = col;
    char *fm = ltng_strdup("");
    int indirect = 0;
    int indirect_dynamic = 0;
    int direct_overload = 0;
    int fr_pc = -1;
    char *fr_cname = NULL;
    char *local_cname = NULL;
    int has_local = find_local_func_binding(table, fname_tok_val, &local_cname);
    int scoped = is_function_name_scoped(table, fname_tok_val);
    /* indirect call through tracked function-reference variable? */
    if (!scoped &&
        symbol_table_get_func_ref(table, fname_tok_val, &fr_cname, &fr_pc)) {
        indirect = 1;
        { free(fm); fm = ltng_strdup(fr_cname); }
    } else if (!scoped) {
        /* dynamic indirect call through plain variable holding function name */
        char *mangled = mangle_name_alloc(fname_tok_val);
        if (symbol_table_has(table, mangled) || symbol_table_has(table, fname_tok_val)) {
            indirect_dynamic = 1;
            const char *vcname = symbol_table_get_cname(table, mangled);
            if (!vcname || !vcname[0]) vcname = symbol_table_get_cname(table, fname_tok_val);
            { free(call->for_var); call->for_var = ltng_strdup(vcname ? vcname : mangled); }
            { free(fm); fm = ltng_strdup("__ltng_indirect"); }
        } else {
            { char *_rn = resolve_func_name(table, fname_tok_val);
              if (_rn) { free(fm); fm = _rn; }
              else { char *_mn = mangle_name_alloc(fname_tok_val); free(fm); fm = _mn; } }
        }
    } else if (has_local) {
        { free(fm); fm = ltng_strdup(local_cname); }
    } else {
        /* top-level call: overload is selected after the arguments are parsed */
        direct_overload = 1;
        { char *_mn = mangle_name_alloc(fname_tok_val); free(fm); fm = _mn; }
    }
    /* If calling a tracked function-ref that is actually a closure (has captures),
       we must dispatch through the variable's closure value (encoded). */
    if (indirect && !indirect_dynamic) {
        ASTNode *tfn = find_function_ast_by_name(fm);
        if (!tfn) tfn = find_function_ast_by_name(fr_cname);
        if (tfn && tfn->capture_count > 0) {
            char *mangled_v = mangle_name_alloc(fname_tok_val);
            const char *vcname = symbol_table_get_cname(table, mangled_v);
            if (!vcname || !vcname[0]) vcname = symbol_table_get_cname(table, fname_tok_val);
            if (!vcname || !vcname[0]) vcname = mangled_v;
            { free(call->for_var); call->for_var = ltng_strdup(vcname); }
            { free(fm); fm = ltng_strdup("__ltng_indirect"); }
            indirect_dynamic = 1;
        }
    }
    if (!direct_overload) {
        { free(call->name); call->name = ltng_strdup(fm); }
        if (!indirect_dynamic && function_first_param_is_base(fm)) {
            call->is_base_assign = 1;
        }
    }
    ASTNode *args = NULL, *alast = NULL;
    int has_named_arg = 0;
    if (first_arg) { args = alast = first_arg; first_arg->next = NULL; }
    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
        while (1) {
            Token at = lexer_peek(lexer);
            int named_arg = 0;
            char *named_key = NULL;
            if (at.type == TOKEN_IDENT) {
                int saved = lexer->current;
                Token idtok = lexer_next(lexer);
                Token eq = lexer_peek(lexer);
                if (eq.type == TOKEN_EQUALS) {
                    lexer_next(lexer); /* consume '=' */
                    named_arg = 1;
                    free(named_key); named_key = ltng_strdup(idtok.value);
                } else {
                    lexer->current = saved;
                }
            }
            /* String literals passed directly */
            if (at.type == TOKEN_STRING && !named_arg) {
                lexer_next(lexer);
                ASTNode *an = create_node(NODE_PARAM, "", "");
                { char *_s = _ltng_cfmt("\"%s\"", at.value); free(an->value); an->value = _s ? _s : ltng_strdup(""); }
                an->var_type = TYPE_STRING;
                an->is_expr = 1;
                if (!args) args = alast = an; else { alast->next = an; alast = an; }
            } else if (at.type == TOKEN_FUNCTION && !named_arg) {
                Token after_fn = lexer->tokens[lexer->current + 1];
                if (after_fn.type == TOKEN_LPAREN) {
                    ASTNode *fn = parse_function(lexer, table, g_enclosing_cname);
                    if (fn && g_program_ref) {
                        fn->next = g_program_ref->functions;
                        g_program_ref->functions = fn;
                    }
                    ASTNode *an = create_node(NODE_PARAM, "", "");
                    { char *_s = _ltng_cfmt("\"%s\"", fn ? fn->name : ""); free(an->value); an->value = _s ? _s : ltng_strdup(""); }
                    an->var_type = TYPE_STRING;
                    an->is_expr = 1;
                    if (!args) args = alast = an; else { alast->next = an; alast = an; }
                } else {
                    /* named function ref not supported as expression here; fall through */
                    char *aexpr = (char*)malloc(256); int aexpr_cap256 = 256; if(aexpr) aexpr[0]=0;
                    VarType avt = collect_expression(lexer, table, &aexpr, &aexpr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                    ASTNode *an = create_node(NODE_PARAM, "", aexpr);
                    an->var_type = avt;
                    an->is_expr = 1;
                    if (!args) args = alast = an; else { alast->next = an; alast = an; }
                }
            } else if (at.type == TOKEN_CHAR && !named_arg) {
                lexer_next(lexer);
                ASTNode *an = create_node(NODE_PARAM, "", "");
                if (at.value[0]) { char *_s = _ltng_cfmt("'%s'", at.value); free(an->value); an->value = _s ? _s : ltng_strdup(""); }
                else { free(an->value); an->value = ltng_strdup("'\\0'"); }
                an->var_type = TYPE_STRING;
                an->is_expr = 1;
                if (!args) args = alast = an; else { alast->next = an; alast = an; }
            } else if (!named_arg && at.type == TOKEN_IDENT && is_callable_ident(table, at.value)) {
                /* function call argument - pass result as string buffer */
                char *cexpr = (char*)malloc(256); int cexpr_cap256 = 256; if(cexpr) cexpr[0]=0;
                VarType carg_type = TYPE_STRING;
                if (try_parse_call_arg(lexer, table, &cexpr, &cexpr_cap256, &carg_type)) {
                    ASTNode *an = create_node(NODE_PARAM, "", cexpr);
                    an->var_type = carg_type;
                    an->is_expr = 1;
                    an->is_variable = 1; /* pass pointer directly (call returns char* buffer) */
                    if (!args) args = alast = an; else { alast->next = an; alast = an; }
                } else {
                    /* complex expression involving call, or plain variable (since is_callable_ident now includes vars) */
                    VarType avt = collect_expression(lexer, table, &cexpr, &cexpr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                    ASTNode *an = create_node(NODE_PARAM, "", cexpr);
                    an->var_type = avt;
                    an->is_expr = 1;
                    if (avt == TYPE_ARRAY) {
                        char *_aem = mangle_name_alloc(at.value);
                        if (symbol_table_has(table, _aem) && symbol_table_get(table, _aem) == TYPE_ARRAY) {
                            an->array_elem_type = symbol_table_get_array_elem_type(table, _aem);
                            an->array_allowed_types = symbol_table_get_array_allowed_types(table, _aem);
                        }
                        free(_aem);
                    }
                    if ((avt == TYPE_STRING || avt == TYPE_OBJECT) && cexpr[0] != '"' && cexpr[0] != '\0') {
                        int simple = 1;
                        for (char *p = cexpr; *p; p++) {
                            if (*p==' '||*p=='\t'||*p=='('||*p==')'||*p=='+'||*p=='*'||*p=='-'||*p=='/'||*p=='%'||*p=='='||*p=='!'||*p=='<'||*p=='>'||*p=='&'||*p=='|'||*p=='?') { simple = 0; break; }
                        }
                        if (simple) an->is_variable = 1;
                    }
                    if (named_arg) {
                        { free(an->for_var); an->for_var = ltng_strdup(named_key); }
                        has_named_arg = 1; (void)has_named_arg;
                    }
                    if (!args) args = alast = an; else { alast->next = an; alast = an; }
                }
            } else if (at.type == TOKEN_LBRACKET) {
                /* Array literal argument: parse as temp array and pass as ah_pack */
                int _al_saved = lexer->current;
                lexer_next(lexer); /* consume [ */
                static int _arg_arr = 0; _arg_arr++;
                char *tmpname = _ltng_cfmt("__arg_arr_%d", _arg_arr);
                char *tmpm = mangle_name_alloc(tmpname);
                free(tmpname);
                ASTNode *arr = create_node(NODE_ARRAY_LIT, tmpm, "");
                if (!parse_array_literal(lexer, table, arr)) {
                    error_state_add(parser_errors, at.line, at.col, "Invalid array literal argument");
                    free_node_list(arr); free(tmpm);
                    skip_to_newline(lexer);
                    break;
                }
                Token _al_next = lexer_peek(lexer);
                if (_al_next.type == TOKEN_DOT || _al_next.type == TOKEN_LBRACKET) {
                    free_node_list(arr); free(tmpm);
                    lexer->current = _al_saved;
                    /* fall through to general expression arg */
                    char *aexpr = (char*)malloc(256); int aexpr_cap256 = 256; if(aexpr) aexpr[0]=0;
                    VarType avt = collect_expression(lexer, table, &aexpr, &aexpr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                    ASTNode *an = create_node(NODE_PARAM, "", aexpr);
                    an->var_type = avt;
                    an->is_expr = 1;
                    if (!args) args = alast = an; else { alast->next = an; alast = an; }
                } else {
                    symbol_table_add(table, tmpm, TYPE_ARRAY);
                    symbol_table_set_array_dims(table, tmpm, arr->array_dim_count, arr->array_dims);
                    symbol_table_set_array_elem_type(table, tmpm, arr->array_elem_type); symbol_table_set_array_allowed_types(table, tmpm, arr->array_allowed_types);
                    const char *cname = symbol_table_get_cname(table, tmpm);
                    ASTNode *letn = create_node(NODE_LET, cname, arr->value);
                    letn->var_type = TYPE_ARRAY;
                    letn->array_dim_count = arr->array_dim_count;
                    letn->array_dims = malloc(arr->array_dim_count * sizeof(int));
                    for (int d = 0; d < arr->array_dim_count; d++) letn->array_dims[d] = arr->array_dims[d];
                    letn->array_elem_count = arr->array_elem_count;
                    letn->array_elem_type = arr->array_elem_type; letn->array_allowed_types = arr->array_allowed_types;
                    letn->is_expr = 0;
                    emit(letn);
                    ASTNode *an = create_node(NODE_PARAM, "", cname);
                    an->var_type = TYPE_ARRAY;
                    an->is_variable = 1;
                    an->is_expr = 1;
                    an->array_elem_type = arr->array_elem_type;
                    an->array_allowed_types = arr->array_allowed_types;
                    if (!args) args = alast = an; else { alast->next = an; alast = an; }
                }
                free(tmpm);
            } else {
                /* Parse as expression (or named arg value) */
                char *aexpr = (char*)malloc(256); int aexpr_cap256 = 256; if(aexpr) aexpr[0]=0;
                VarType avt = collect_expression(lexer, table, &aexpr, &aexpr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                ASTNode *an = create_node(NODE_PARAM, "", aexpr);
                an->var_type = avt;
                an->is_expr = 1;
                if (avt == TYPE_ARRAY && at.type == TOKEN_IDENT) {
                    char *_aem = mangle_name_alloc(at.value);
                    if (symbol_table_has(table, _aem) && symbol_table_get(table, _aem) == TYPE_ARRAY) {
                        an->array_elem_type = symbol_table_get_array_elem_type(table, _aem);
                        an->array_allowed_types = symbol_table_get_array_allowed_types(table, _aem);
                    }
                    free(_aem);
                }
                if ((avt == TYPE_STRING || avt == TYPE_OBJECT) && aexpr[0] != '"' && aexpr[0] != '\0') {
                    int simple = 1;
                    for (char *p = aexpr; *p; p++) {
                        if (*p==' '||*p=='\t'||*p=='('||*p==')'||*p=='+'||*p=='*'||*p=='-'||*p=='/'||*p=='%'||*p=='='||*p=='!'||*p=='<'||*p=='>'||*p=='&'||*p=='|'||*p=='?') { simple = 0; break; }
                    }
                    if (simple) an->is_variable = 1;
                }
                if (named_arg) {
                    { free(an->for_var); an->for_var = ltng_strdup(named_key); }
                    has_named_arg = 1;
                }
                if (!args) args = alast = an; else { alast->next = an; alast = an; }
            }
            if (lexer_peek(lexer).type == TOKEN_COMMA) { lexer_next(lexer); continue; }
            break;
        }
    }
    if (lexer_peek(lexer).type == TOKEN_RPAREN) lexer_next(lexer);
    else { error_state_add(parser_errors, line, col, "Expected ')' after function arguments"); }

    /* Resolve the target and expand defaults / variadic arguments. */
    ASTNode *fn_def = NULL;
    FuncInfo *fi = NULL;
    if (direct_overload) {
        int group = 0;
        fi = resolve_overload(fname_tok_val, args, line, col, &group);
        int no_match = 0;
        if (!fi) {
            if (group > 1) {
                int supplied = 0;
                for (ASTNode *a = args; a; a = a->next) supplied++;
                char *msg = _ltng_cfmt("No matching overload for '%s' with %d argument(s)", fname_tok_val, supplied);
                error_state_add(parser_errors, line, col, msg ? msg : "");
                free(msg);
            }
            no_match = 1;
            (void)no_match;
            /* Pick the first candidate so codegen can continue after an error. */
            for (int i = 0; i < g_func_count; i++) {
                if (g_funcs[i].top_level && strcmp(g_funcs[i].src, fname_tok_val) == 0) {
                    fi = &g_funcs[i];
                    break;
                }
            }
        }
        if (fi) {
            { free(fm); fm = ltng_strdup(fi->name); }
            fn_def = find_function_node_by_cname(fi->name);
        }
        { free(call->name); call->name = ltng_strdup(fm); }
        if (!indirect_dynamic && function_first_param_is_base(fm)) {
            call->is_base_assign = 1;
        }
    } else if (!indirect_dynamic) {
        fn_def = find_function_node_by_cname(fm);
        if (!fn_def) fn_def = find_function_ast_by_name(fm);
    }

    if (!indirect_dynamic && (fi || fn_def)) {
        ASTNode *rest = NULL;
        ASTNode *eff = expand_call_args(lexer, table, fi, fn_def, args,
                                        fname_tok_val, line, col, &rest);
        call->rest_args = rest;
        call->args = eff;
    } else {
        call->args = args;
    }
    return call;
}

void record_return_obj_schema(const char *obj_base) {
    if (!obj_base || !obj_base[0] || !(g_enclosing_cname ? g_enclosing_cname[0] : 0)) return;
    if (!obj_lookup(obj_base)) return;
    FuncInfo *fi = find_funcinfo_by_cname(g_enclosing_cname);
    if (fi && fi->return_obj_base[0] == '\0') {
        { free(fi->return_obj_base); fi->return_obj_base = ltng_strdup(obj_base); }
    }
    ASTNode *fn = find_function_node_by_cname(g_enclosing_cname);
    if (fn && fn->return_obj_base[0] == '\0') {
        { free(fn->return_obj_base); fn->return_obj_base = ltng_strdup(obj_base); }
    }
}

void parse_return(Lexer *lexer, SymbolTable *table) {
    Token kw = lexer_next(lexer);
    if (!g_in_function) {
        error_state_add(parser_errors, kw.line, kw.col,
            "'return' can only be used inside a function");
        skip_to_newline(lexer);
        return;
    }
    char *expr = (char*)malloc(256); if(expr) expr[0]=0;
    expr[0] = '\0';
    VarType etype = TYPE_INT;
    Token next = lexer_peek(lexer);
    if (next.type != TOKEN_NEWLINE && next.type != TOKEN_EOF && next.type != TOKEN_RBRACE) {
        /* anonymous function expression: return function(params) { ... } */
        if (next.type == TOKEN_FUNCTION) {
            Token after_fn = lexer->tokens[lexer->current + 1];
            if (after_fn.type == TOKEN_LPAREN) {
                ASTNode *fn = parse_function(lexer, table, g_enclosing_cname);
                if (fn && g_program_ref) { fn->next = g_program_ref->functions; g_program_ref->functions = fn; }
                char *fval = (char*)malloc(256); if(fval) fval[0]=0;
                if (fn && fn->capture_count > 0) {
                    char *expr = (char*)malloc(256); if(expr) expr[0]=0;
                    SNPRINTF_FULL(expr, (int){0}, "\"%s\"", fn->name);
                    for (int ci = 0; ci < fn->capture_count; ci++) {
                        char *tmp = (char*)malloc(256); if(tmp) tmp[0]=0;
                        SNPRINTF_FULL(tmp, (int){0}, "_ltng_add_sn(_ltng_add_sn(%s,\"\\001\"),_ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s)))", expr, fn->captures[ci]);
                        SNPRINTF_FULL(expr, (int){0}, "%s", tmp);
                    }
                    SNPRINTF_FULL(fval, (int){0}, "%s", expr);
                } else {
                    SNPRINTF_FULL(fval, (int){0}, "\"%s\"", fn ? fn->name : "");
                }
                ASTNode *node = create_node(NODE_RETURN, "", fval);
                node->line = kw.line; node->col = kw.col;
                node->var_type = TYPE_STRING;
                node->is_expr = 1;
                emit(node);
                return;
            }
        }
        /* named function reference: return someFunc */
        if (next.type == TOKEN_IDENT) {
            Token after_fnref = (lexer->current + 1 < lexer->count) ? lexer->tokens[lexer->current + 1] : next;
            if (after_fnref.type == TOKEN_NEWLINE || after_fnref.type == TOKEN_EOF || after_fnref.type == TOKEN_RBRACE) {
                char *mangled_ref = mangle_name_alloc(next.value);
                int is_var = symbol_table_has(table, mangled_ref) || symbol_table_has(table, next.value);
                char *ref_cname = NULL; int ref_pc = -1;
                if (!is_var && resolve_func_ref_info(table, next.value, &ref_cname, &ref_pc)) {
                    lexer_next(lexer);
                    ASTNode *_rfn = find_function_ast_by_name(ref_cname);
                    char *fval = (char*)malloc(256); if(fval) fval[0]=0;
                    if (_rfn && _rfn->capture_count > 0) {
                        SNPRINTF_FULL(fval, (int){0}, "\"%s\"", ref_cname);
                        for (int _ci = 0; _ci < _rfn->capture_count; _ci++) {
                            char *_old = fval;
                            fval = _ltng_cfmt("_ltng_add_sn(_ltng_add_sn(%s,\"\\001\"),_ltng_ptr_to_str((void*)_ltng_cap_mkbox(&%s)))", _old ? _old : "\"\"", _rfn->captures[_ci]);
                            free(_old);
                        }
                    } else {
                        SNPRINTF_FULL(fval, (int){0}, "\"%s\"", ref_cname);
                    }
                    ASTNode *node = create_node(NODE_RETURN, "", fval);
                    node->line = kw.line; node->col = kw.col;
                    node->var_type = TYPE_STRING;
                    node->is_expr = 1;
                    emit(node);
                    return;
                }
            }
        }
        /* sole string literal (only if nothing follows - otherwise full expression) */
        if (next.type == TOKEN_STRING) {
            int saved = lexer->current;
            lexer_next(lexer);
            Token after = lexer_peek(lexer);
            lexer->current = saved;
            if (after.type == TOKEN_NEWLINE || after.type == TOKEN_EOF || after.type == TOKEN_RBRACE) {
                if (strstr(next.value, "{(") != NULL) {
                    /* interpolated string: fall through to expression parsing */
                } else {
                    lexer_next(lexer);
                    SNPRINTF_FULL(expr, (int){0}, "\"%s\"", next.value);
                    etype = TYPE_STRING;
                    ASTNode *node = create_node(NODE_RETURN, "", expr);
    node->line = kw.line; node->col = kw.col;
                    node->var_type = etype;
                    node->is_expr = 1;
                    emit(node);
                    return;
                }
            }
            /* fall through to full expression parsing */
        }
        /* sole bool literal */
        if (next.type == TOKEN_IDENT && is_bool_value(next.value)) {
            int saved = lexer->current;
            Token btok = lexer_next(lexer);
            Token after = lexer_peek(lexer);
            lexer->current = saved;
            if (after.type == TOKEN_NEWLINE || after.type == TOKEN_EOF || after.type == TOKEN_RBRACE) {
                lexer_next(lexer);
                SNPRINTF_FULL(expr, (int){0}, "%s", (strcmp(btok.value, "true") == 0 || strcmp(btok.value, "t") == 0) ? "1" : "0");
                etype = TYPE_BOOL;
                ASTNode *node = create_node(NODE_RETURN, "", expr);
                node->line = kw.line; node->col = kw.col;
                node->var_type = etype;
                node->is_expr = 1;
                emit(node);
                return;
            }
            /* fall through to full expression parsing */
        }
        /* sole variable - pass through while preserving its type when known */
        if (next.type == TOKEN_IDENT && !is_bool_value(next.value) && !is_type_keyword(next.value) && !is_function_name_scoped(table, next.value)) {
            int saved = lexer->current;
            Token id = lexer_next(lexer);
            Token after = lexer_peek(lexer);
            lexer->current = saved;
            if (after.type == TOKEN_NEWLINE || after.type == TOKEN_EOF || after.type == TOKEN_RBRACE) {
                lexer_next(lexer);
                char *m = mangle_name_alloc(id.value);
                if (!symbol_table_has(table, m) && !symbol_table_has(table, id.value)) {
                    char *errmsg = _ltng_cfmt("Variable '%s' not declared", id.value);
                    error_state_add(parser_errors, id.line, id.col, errmsg ? errmsg : "");
                    free(errmsg);
                    free(m);
                    ASTNode *node = create_node(NODE_RETURN, "", "0");
                    node->line = kw.line; node->col = kw.col;
                    node->var_type = TYPE_INT;
                    node->is_expr = 1;
                    emit(node);
                    return;
                }
                const char *cname = symbol_table_get_cname(table, m);
                SNPRINTF_FULL(expr, (int){0}, "%s", cname);
                if (expr[0]) {} /* growable */
                VarType vtype2 = TYPE_STRING;
                if (symbol_table_has(table, m)) vtype2 = symbol_table_get(table, m);
                /* Preserve legacy pass-through for dynamic/string/object values, but keep
                   typed numeric/bool returns for known-typed variables. Value-initialized
                   locals are dtype-unlocked by default, so infer from current known type
                   (excluding untyped/dynamic parameters). For parameters with default
                   values of known types, prefer that type for inference/return. */
                if (vtype2 == TYPE_ARRAY) {
                    etype = TYPE_ARRAY;
                    SNPRINTF_FULL(expr, (int){0}, "_ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap)", cname, cname, cname);
                    if ((g_enclosing_cname ? g_enclosing_cname[0] : 0)) {
                        FuncInfo *efi = find_funcinfo_by_cname(g_enclosing_cname);
                        if (efi) {
                            efi->return_type = TYPE_ARRAY; efi->has_return_type = 1;
                            if (efi->return_array_elem_type == TYPE_NULL)
                                efi->return_array_elem_type = symbol_table_get_array_elem_type(table, m);
                            if (efi->return_array_allowed_types == 0)
                                efi->return_array_allowed_types = symbol_table_get_array_allowed_types(table, m);
                        }
                    }
                } else if (vtype2 == TYPE_OBJECT) {
                    etype = TYPE_OBJECT;
                } else if ((vtype2 == TYPE_INT || vtype2 == TYPE_FLOAT || vtype2 == TYPE_NUM || vtype2 == TYPE_BOOL) &&
                           (symbol_table_get_locked(table, m) || !symbol_table_is_param(table, m))) {
                    etype = vtype2;
                    if (vtype2 == TYPE_INT) SNPRINTF_FULL(expr, (int){0}, "atoll(%s)", cname);
                    else if (vtype2 == TYPE_FLOAT || vtype2 == TYPE_NUM) SNPRINTF_FULL(expr, (int){0}, "atof(%s)", cname);
                    else SNPRINTF_FULL(expr, (int){0}, "(%s[0]=='t'?1:0)", cname);
                } else {
                    /* Try param default type */
                    VarType pdt = TYPE_NULL;
                    if ((g_enclosing_cname ? g_enclosing_cname[0] : 0)) {
                        FuncInfo *efi = find_funcinfo_by_cname(g_enclosing_cname);
                        if (efi) {
                            for (int pi = 0; pi < efi->param_count; pi++) {
                                if (strcmp(efi->param_names[pi], id.value) == 0) {
                                    if (efi->has_default[pi]) pdt = efi->def_type[pi];
                                    break;
                                }
                            }
                        }
                    }
                    if (pdt == TYPE_INT || pdt == TYPE_FLOAT || pdt == TYPE_NUM || pdt == TYPE_BOOL) {
                        etype = pdt;
                        if (pdt == TYPE_INT) SNPRINTF_FULL(expr, (int){0}, "atoll(%s)", cname);
                        else if (pdt == TYPE_FLOAT || pdt == TYPE_NUM) SNPRINTF_FULL(expr, (int){0}, "atof(%s)", cname);
                        else SNPRINTF_FULL(expr, (int){0}, "(%s[0]=='t'?1:0)", cname);
                    } else {
                        /* Untyped/dynamic passthrough: keep dynamic (runtime infers dtype). */
                        etype = TYPE_NULL;
                    }
                }
                ASTNode *node = create_node(NODE_RETURN, "", expr);
                node->var_type = etype;
                node->is_expr = 1;
                node->is_variable = (etype == TYPE_OBJECT || etype == TYPE_STRING || etype == TYPE_NULL) ? 1 : 0;
                /* Mark pure pass-through of an untyped parameter (no default type coercion)
                   so call sites can specialize return type when feasible. */
                if ((etype == TYPE_STRING || etype == TYPE_NULL) && symbol_table_is_param(table, m) && (g_enclosing_cname ? g_enclosing_cname[0] : 0)) {
                    int _is_pt = 1;
                    /* exclude if param has a concrete default type (we'd have taken pdt branch above) */
                    VarType _pdt2 = TYPE_NULL;
                    FuncInfo *_efi2 = find_funcinfo_by_cname(g_enclosing_cname);
                    if (_efi2) {
                        for (int _pi = 0; _pi < _efi2->param_count; _pi++) {
                            if (strcmp(_efi2->param_names[_pi], id.value) == 0) {
                                if (_efi2->has_default[_pi] && _efi2->def_type[_pi] != TYPE_NULL &&
                                    (_efi2->def_type[_pi] == TYPE_INT || _efi2->def_type[_pi] == TYPE_FLOAT || _efi2->def_type[_pi] == TYPE_NUM || _efi2->def_type[_pi] == TYPE_BOOL))
                                    _is_pt = 0;
                                if (_is_pt) node->passthrough_param = _pi;
                                break;
                            }
                        }
                    }
                    (void)_pdt2;
                }
                if (etype == TYPE_OBJECT) record_return_obj_schema(cname);
                /* Step 6/7: reject provably incompatible locked-variable returns */
                if ((g_enclosing_cname ? g_enclosing_cname[0] : 0)) {
                    FuncInfo *_efi_rt = find_funcinfo_by_cname(g_enclosing_cname);
                    if (_efi_rt && _efi_rt->has_return_type && _efi_rt->return_type != TYPE_VOID) {
                        int _locked = symbol_table_get_locked(table, m);
                        VarType _svt = symbol_table_get(table, m);
                        if (_locked && _svt != TYPE_NULL) {
                            VarType _want = _efi_rt->return_type;
                            int _ok = 0;
                            if (_svt == _want) _ok = 1;
                            else if ((_svt == TYPE_INT || _svt == TYPE_FLOAT || _svt == TYPE_NUM) && (_want == TYPE_INT || _want == TYPE_FLOAT || _want == TYPE_NUM)) _ok = 1;
                            else if (_want == TYPE_STRING && (_svt == TYPE_CHAR || _svt == TYPE_STRING || _svt == TYPE_BOOL || _svt == TYPE_INT || _svt == TYPE_FLOAT || _svt == TYPE_NUM)) _ok = 1;
                            else if (_want == TYPE_CHAR && (_svt == TYPE_CHAR || _svt == TYPE_STRING)) _ok = 1;
                            else if (_want == TYPE_BOOL && (_svt == TYPE_BOOL || _svt == TYPE_INT)) _ok = 1;
                            if (!_ok) {
                                char *_msg = _ltng_cfmt("Return type mismatch in function '%s': expected '%s'", _efi_rt->src[0] ? _efi_rt->src : _efi_rt->name, type_name_str(_want));
                                error_state_add(parser_errors, kw.line, kw.col, _msg ? _msg : "");
                                free(_msg);
                            }
                        }
                    }
                }
                emit(node);
                return;
            }
        }
        /* sole function call */
        /* Skip try_parse_sole_call_expr for array.push/pop */
        if (!(lexer->current + 2 < lexer->count &&
              lexer->tokens[lexer->current + 1].type == TOKEN_DOT &&
              lexer->tokens[lexer->current + 2].type == TOKEN_IDENT &&
              (strcmp(lexer->tokens[lexer->current + 2].value, "push") == 0 ||
               strcmp(lexer->tokens[lexer->current + 2].value, "pop") == 0))) {
            char *sole_call_cname = NULL;
            VarType sole_call_type = TYPE_STRING;
            int expr_cap256_4 = 256; if (try_parse_sole_call_expr(lexer, table, &expr, &expr_cap256_4, 1, &sole_call_type, &sole_call_cname)) {
                etype = sole_call_type;
                if (etype == TYPE_NULL || etype == TYPE_VOID) etype = TYPE_STRING;
                if (etype == TYPE_ARRAY && (g_enclosing_cname ? g_enclosing_cname[0] : 0)) {
                    FuncInfo *efi = find_funcinfo_by_cname(g_enclosing_cname);
                    if (efi) {
                        efi->return_type = TYPE_ARRAY; efi->has_return_type = 1;
                        if (sole_call_cname) {
                            FuncInfo *_cfi = find_funcinfo_by_cname(sole_call_cname);
                            if (_cfi) {
                                if (efi->return_array_elem_type == TYPE_NULL) efi->return_array_elem_type = _cfi->return_array_elem_type;
                                if (efi->return_array_allowed_types == 0) efi->return_array_allowed_types = _cfi->return_array_allowed_types;
                            }
                        }
                    }
                }
                ASTNode *node = create_node(NODE_RETURN, "", expr);
                node->var_type = etype;
                node->is_expr = 1;
                node->fs_sc = 1; /* marker: value is a bare call returning char* buffer */
                emit(node);
                return;
            }
        }
        /* object literal return: return { default = "x" v = 1 } */
        if (next.type == TOKEN_LBRACE) {
            lexer_next(lexer); /* consume { */
            char *temp_mangled = _ltng_cfmt("__ret_obj_%d", g_ret_obj_count++);
            symbol_table_add(table, temp_mangled, TYPE_OBJECT);
            parse_object_literal(lexer, table, temp_mangled, 0, 0);
            /* parse_object_literal emitted a NODE_LET to init fields; now emit return */
            ASTNode *node = create_node(NODE_RETURN, "", temp_mangled);
            node->var_type = TYPE_OBJECT;
            node->is_expr = 1;
            node->is_variable = 1;
            record_return_obj_schema(temp_mangled);
            emit(node);
            return;
        }
        /* array literal return: return [1,2,3] */
        if (next.type == TOKEN_LBRACKET) {
            int _al_saved = lexer->current;
            lexer_next(lexer); /* consume [ */
            static int _ret_arr = 0; _ret_arr++;
            char *temp_mangled = _ltng_cfmt("__ret_arr_%d", _ret_arr);
            ASTNode *arr = create_node(NODE_ARRAY_LIT, temp_mangled, "");
            if (!parse_array_literal(lexer, table, arr)) {
                error_state_add(parser_errors, kw.line, kw.col, "Invalid array literal in return");
                skip_to_newline(lexer);
                free(temp_mangled);
                return;
            }
            Token _al_next = lexer_peek(lexer);
            if (_al_next.type == TOKEN_DOT || _al_next.type == TOKEN_LBRACKET) {
                free_node_list(arr);
                free(temp_mangled);
                lexer->current = _al_saved;
                char *_expr = (char*)malloc(256); int _expr_cap256 = 256; if(_expr) _expr[0]=0;
                VarType _etype = collect_expression(lexer, table, &_expr, &_expr_cap256, 0, 0, NULL,NULL,NULL,NULL);
                if (_etype == TYPE_ARRAY) {
                    if ((g_enclosing_cname ? g_enclosing_cname[0] : 0)) {
                        FuncInfo *efi = find_funcinfo_by_cname(g_enclosing_cname);
                        if (efi) { efi->return_type = TYPE_ARRAY; efi->has_return_type = 1; }
                    }
                }
                ASTNode *node = create_node(NODE_RETURN, "", _expr);
                node->var_type = _etype;
                node->is_expr = 1;
                emit(node);
                return;
            }
            symbol_table_add(table, temp_mangled, TYPE_ARRAY);
            symbol_table_set_array_dims(table, temp_mangled, arr->array_dim_count, arr->array_dims);
            symbol_table_set_array_elem_type(table, temp_mangled, arr->array_elem_type);
            const char *cname = symbol_table_get_cname(table, temp_mangled);
            ASTNode *letn = create_node(NODE_LET, cname, arr->value);
            letn->var_type = TYPE_ARRAY;
            letn->array_dim_count = arr->array_dim_count;
            letn->array_dims = malloc(arr->array_dim_count * sizeof(int));
            for (int d = 0; d < arr->array_dim_count; d++) letn->array_dims[d] = arr->array_dims[d];
            letn->array_elem_count = arr->array_elem_count;
            letn->array_elem_type = arr->array_elem_type; letn->array_allowed_types = arr->array_allowed_types;
            letn->is_expr = 0;
            emit(letn);
            char *pack = _ltng_cfmt("_ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap)", cname, cname, cname);
            ASTNode *node = create_node(NODE_RETURN, "", pack ? pack : "");
            node->var_type = TYPE_ARRAY;
            node->is_expr = 1;
            emit(node);
            if ((g_enclosing_cname ? g_enclosing_cname[0] : 0)) {
                FuncInfo *efi = find_funcinfo_by_cname(g_enclosing_cname);
                if (efi) {
                    efi->return_type = TYPE_ARRAY; efi->has_return_type = 1;
                    if (efi->return_array_elem_type == TYPE_NULL) efi->return_array_elem_type = arr->array_elem_type;
                    if (efi->return_array_allowed_types == 0) efi->return_array_allowed_types = arr->array_allowed_types;
                    if (efi->return_array_elem_type == TYPE_NULL || efi->return_array_elem_type == TYPE_STRING) {
                        const char *pat = "_ltng_arr_get(";
                        const char *suf = "__ah->d";
                        const char *p2 = arr->value ? arr->value : "";
                        char *pname2 = NULL; int seen2 = 0; int multi = 0;
                        while ((p2 = strstr(p2, pat)) != NULL) {
                            p2 += strlen(pat);
                            while (*p2 == ' ' || *p2 == '\t') p2++;
                            const char *q2 = strstr(p2, suf);
                            if (!q2) break;
                            size_t nl = (size_t)(q2 - p2);
                            if (nl == 0) { multi = 1; break; }
                            char *cur = (char*)malloc(nl + 1);
                            if (!cur) { multi = 1; break; }
                            memcpy(cur, p2, nl); cur[nl] = 0;
                            if (seen2 == 0) { pname2 = cur; }
                            else if (strcmp(pname2, cur) != 0) { free(cur); multi = 1; break; }
                            else { free(cur); }
                            seen2++; p2 = q2 + strlen(suf);
                        }
                        if (seen2 >= 1 && !multi && pname2) {
                            for (int _pi = 0; _pi < efi->param_count; _pi++) {
                                char *_pm = mangle_name_alloc(efi->param_names[_pi] ? efi->param_names[_pi] : "");
                                int _match = (_pm && strcmp(_pm, pname2) == 0);
                                free(_pm);
                                if (_match) { efi->return_array_source_param = _pi; break; }
                            }
                        }
                        free(pname2);
                    }
                }
            }
            free(pack);
            free(temp_mangled);
            return;
        }
        /* array copy/slice return: return a.copy() / return a.slice(...) */
        if (next.type == TOKEN_IDENT && !is_type_keyword(next.value) && !is_bool_value(next.value)) {
            char *rm_src = mangle_name_alloc(next.value);
            if (symbol_table_has(table, rm_src) && symbol_table_get(table, rm_src) == TYPE_ARRAY &&
                lexer->current + 2 < lexer->count &&
                lexer->tokens[lexer->current + 1].type == TOKEN_DOT &&
                (lexer->tokens[lexer->current + 2].type == TOKEN_IDENT || token_is_name(lexer->tokens[lexer->current + 2])) &&
                (strcmp(lexer->tokens[lexer->current + 2].value, "copy") == 0 ||
                 strcmp(lexer->tokens[lexer->current + 2].value, "slice") == 0) &&
                lexer->current + 3 < lexer->count && lexer->tokens[lexer->current + 3].type == TOKEN_LPAREN) {
                int saved_r = lexer->current;
                lexer_next(lexer); /* ident */
                lexer_next(lexer); /* dot */
                Token mname_r = lexer_next(lexer);
                lexer_next(lexer); /* ( */
                char *start_expr = NULL; char *end_expr = NULL;
                if (strcmp(mname_r.value, "slice") == 0) {
                    start_expr = (char*)malloc(256); int start_expr_cap256 = 256; if(start_expr) start_expr[0]=0;
                    collect_expression(lexer, table, &start_expr, &start_expr_cap256, 1, 1, NULL,NULL,NULL,NULL);
                    if (lexer_peek(lexer).type == TOKEN_COMMA) lexer_next(lexer);
                    end_expr = (char*)malloc(256); int end_expr_cap256 = 256; if(end_expr) end_expr[0]=0;
                    collect_expression(lexer, table, &end_expr, &end_expr_cap256, 1, 0, NULL,NULL,NULL,NULL);
                }
                if (lexer_peek(lexer).type == TOKEN_RPAREN) lexer_next(lexer);
                /* only if this is the sole expression */
                Token after_r = lexer_peek(lexer);
                if (after_r.type == TOKEN_NEWLINE || after_r.type == TOKEN_EOF || after_r.type == TOKEN_RBRACE) {
                    const char *src_cname = symbol_table_get_cname(table, rm_src);
                    static int _ret_ac = 0; _ret_ac++;
                    char *tmpname = _ltng_cfmt("__ret_ac_%d", _ret_ac);
                    char *tmpm = mangle_name_alloc(tmpname);
                    free(tmpname);
                    symbol_table_add(table, tmpm, TYPE_ARRAY);
                    VarType src_et = symbol_table_get_array_elem_type(table, rm_src);
                    symbol_table_set_array_elem_type(table, tmpm, src_et);
                    int *_dims=NULL; int _dc=0;
                    if (symbol_table_get_array_dims(table, rm_src, &_dims, &_dc)) symbol_table_set_array_dims(table, tmpm, _dc, _dims);
                    ASTNode *tn = create_node(strcmp(mname_r.value,"copy")==0 ? NODE_ARRAY_COPY : NODE_ARRAY_SLICE, tmpm, (char*)src_cname);
                    if (strcmp(mname_r.value, "slice") == 0) {
                        char *idx = _ltng_cfmt("%s,%s", start_expr ? start_expr : "0", end_expr ? end_expr : "0");
                        free(tn->array_index); tn->array_index = idx ? idx : ltng_strdup("0,0");
                    }
                    tn->var_type = TYPE_ARRAY;
                    tn->array_elem_type = src_et; tn->array_allowed_types = symbol_table_get_array_allowed_types(table, rm_src);
                    symbol_table_set_array_allowed_types(table, tmpm, tn->array_allowed_types);
                    tn->array_elem_count = -1;
                    tn->is_expr = 1;
                    emit(tn);
                    char *pack = _ltng_cfmt("_ltng_ah_pack(%s__ah->d, %s__ah->len, %s__ah->cap)", tmpm, tmpm, tmpm);
                    ASTNode *node = create_node(NODE_RETURN, "", pack ? pack : "");
                    node->var_type = TYPE_ARRAY;
                    node->is_expr = 1;
                    emit(node);
                    if ((g_enclosing_cname ? g_enclosing_cname[0] : 0)) {
                        FuncInfo *efi = find_funcinfo_by_cname(g_enclosing_cname);
                        if (efi) {
                            efi->return_type = TYPE_ARRAY; efi->has_return_type = 1;
                            if (efi->return_array_elem_type == TYPE_NULL) efi->return_array_elem_type = src_et;
                            if (efi->return_array_allowed_types == 0) efi->return_array_allowed_types = symbol_table_get_array_allowed_types(table, rm_src);
                            if (efi->return_array_elem_type == TYPE_NULL && symbol_table_is_param(table, rm_src)) {
                                for (int _pi = 0; _pi < efi->param_count; _pi++) {
                                    char *_pm = mangle_name_alloc(efi->param_names[_pi] ? efi->param_names[_pi] : "");
                                    int _match = (_pm && strcmp(_pm, rm_src) == 0);
                                    free(_pm);
                                    if (_match) { efi->return_array_source_param = _pi; break; }
                                }
                            }
                        }
                    }
                    free(pack); free(start_expr); free(end_expr); free(rm_src);
                    return;
                }
                /* not sole expression, restore and fall through */
                free(start_expr); free(end_expr);
                lexer->current = saved_r;
            }
            free(rm_src);
        }
        /* Detect sole conversion call for return type inference */
        VarType conv_override = TYPE_NULL;
        {
            Token ct = lexer_peek(lexer);
            if (ct.type == TOKEN_IDENT && is_type_conversion(ct.value) &&
                lexer->current + 1 < lexer->count && lexer->tokens[lexer->current + 1].type == TOKEN_LPAREN) {
                /* check if sole: conv(...) followed by end-of-statement */
                int i = lexer->current + 2, depth = 1, sole = 0;
                while (i < lexer->count && depth > 0) {
                    TokenType tt = lexer->tokens[i].type;
                    if (tt == TOKEN_LPAREN) depth++;
                    else if (tt == TOKEN_RPAREN) { depth--; if (depth == 0) { i++; break; } }
                    else if (tt == TOKEN_NEWLINE || tt == TOKEN_EOF) { depth = -1; break; }
                    i++;
                }
                if (depth == 0) {
                    if (i >= lexer->count) sole = 1;
                    else { TokenType tt = lexer->tokens[i].type; if (tt == TOKEN_NEWLINE || tt == TOKEN_EOF || tt == TOKEN_RBRACE) sole = 1; }
                }
                if (sole) {
                    if (strcmp(ct.value, "toint") == 0 || strcmp(ct.value, "int") == 0) conv_override = TYPE_INT;
                    else if (strcmp(ct.value, "tofloat") == 0 || strcmp(ct.value, "float") == 0) conv_override = TYPE_FLOAT;
                    else if (strcmp(ct.value, "tonum") == 0 || strcmp(ct.value, "num") == 0) conv_override = TYPE_NUM;
                    else if (strcmp(ct.value, "tobool") == 0 || strcmp(ct.value, "bool") == 0) conv_override = TYPE_BOOL;
                    else if (strcmp(ct.value, "tochar") == 0 || strcmp(ct.value, "char") == 0) conv_override = TYPE_CHAR;
                    else if (strcmp(ct.value, "tostring") == 0 || strcmp(ct.value, "string") == 0) conv_override = TYPE_STRING;
                }
            }
        }
        int _esl=0,_esc=0,_eel=0,_eec=0;
        int expr_cap256_5 = 256; etype = collect_expression(lexer, table, &expr, &expr_cap256_5, 0, 0, NULL, NULL, NULL, NULL);
        _esl=g_expr_sl; _esc=g_expr_sc; _eel=g_expr_el; _eec=g_expr_ec;
        ASTNode *node = create_node(NODE_RETURN, "", expr);
        node->v_sl=_esl; node->v_sc=_esc; node->v_el=_eel; node->v_ec=_eec;
        node->line = kw.line; node->col = kw.col;
        node->var_type = etype;
        node->is_expr = 1;
        if (conv_override != TYPE_NULL) node->fs_sl = 1000 + (int)conv_override; /* marker: sole conversion return */
        emit(node);
        return;
    }
    /* bare return (no value) */
    ASTNode *node = create_node(NODE_RETURN, "", expr);
    node->line = kw.line; node->col = kw.col;
    node->var_type = TYPE_VOID;
    node->is_expr = 0;
    emit(node);
}

void parse_exit(Lexer *lexer, SymbolTable *table) {
    Token kw = lexer_next(lexer);
    char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
    expr[0] = '\0';
    Token next = lexer_peek(lexer);
    if (next.type == TOKEN_NEWLINE || next.type == TOKEN_EOF || next.type == TOKEN_RBRACE) {
        error_state_add(parser_errors, kw.line, kw.col,
            "Expected integer expression after 'exit'");
        skip_to_newline(lexer);
        return;
    }
    VarType etype = collect_expression(lexer, table, &expr, &expr_cap256, 0, 0, NULL, NULL, NULL, NULL);
    int esl=g_expr_sl,esc=g_expr_sc,eel=g_expr_el,eec=g_expr_ec;
    if (etype != TYPE_INT && etype != TYPE_FLOAT && etype != TYPE_NUM) {
        error_state_add(parser_errors, kw.line, kw.col,
            "Expected numeric expression after 'exit'");
        skip_to_newline(lexer);
        return;
    }
    ASTNode *node = create_node(NODE_EXIT, "", expr);
    node->line = kw.line; node->col = kw.col;
    node->v_sl=esl; node->v_sc=esc; node->v_el=eel; node->v_ec=eec;
    node->var_type = etype;
    node->is_expr = 1;
    emit(node);
}


int is_ident_start_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
int is_ident_char(char c) { return is_ident_start_char(c) || (c >= '0' && c <= '9'); }

void add_capture_name(char ***names, int *count, int *cap, const char *name) {
    if (!names || !count || !cap || !name || !name[0]) return;
    if (strncmp(name, "_ltng", 5) == 0) return;
    for (int i = 0; i < *count; i++) if ((*names)[i] && strcmp((*names)[i], name) == 0) return;
    if (*count >= *cap) {
        int nc = *cap ? (*cap * 2) : 32;
        char **nn = (char**)realloc(*names, (size_t)nc * sizeof(char*));
        if (!nn) return;
        *names = nn; *cap = nc;
    }
    (*names)[*count] = ltng_strdup(name);
    (*count)++;
}

void collect_idents_from_str(const char *s, char ***names, int *count, int *cap) {
    if (!s) return;
    for (int i = 0; s[i]; ) {
        if (is_ident_start_char(s[i])) {
            int start = i;
            while (s[i] && is_ident_char(s[i])) i++;
            int len = i - start;
            char *buf = (char*)malloc((size_t)len + 1);
            if (!buf) return;
            memcpy(buf, s + start, (size_t)len);
            buf[len] = 0;
            add_capture_name(names, count, cap, buf);
            free(buf);
        } else if (s[i] == '"') {
            i++; while (s[i] && s[i] != '"') { if (s[i] == '\\' && s[i+1]) i += 2; else i++; }
            if (s[i] == '"') i++;
        } else if (s[i] == '\'') {
            i++; while (s[i] && s[i] != '\'') { if (s[i] == '\\' && s[i+1]) i += 2; else i++; }
            if (s[i] == '\'') i++;
        } else {
            i++;
        }
    }
}

void collect_declared_locals(ASTNode *node, char ***names, int *count, int *cap, int depth) {
    if (!node || depth > 128) return;
    if (node->type == NODE_LET || node->type == NODE_CONST) {
        if (node->name[0]) add_capture_name(names, count, cap, node->name);
    }
    if (node->type == NODE_FUNCTION) return;
    collect_declared_locals(node->body, names, count, cap, depth + 1);
    collect_declared_locals(node->orelse, names, count, cap, depth + 1);
    collect_declared_locals(node->else_body, names, count, cap, depth + 1);
    collect_declared_locals(node->cases, names, count, cap, depth + 1);
    collect_declared_locals(node->params, names, count, cap, depth + 1);
    collect_declared_locals(node->next, names, count, cap, depth + 1);
}

void collect_used_idents(ASTNode *node, char ***names, int *count, int *cap, int depth) {
    if (!node || depth > 128) return;
    if (node->type == NODE_FUNCTION) { collect_used_idents(node->next, names, count, cap, depth); return; }
    if (node->type == NODE_READ && node->name[0]) add_capture_name(names, count, cap, node->name);
    if (node->type == NODE_CALL) {
        if (strcmp(node->name, "__ltng_indirect") == 0 && node->for_var[0])
            add_capture_name(names, count, cap, node->for_var);
    }
    collect_idents_from_str(node->value, names, count, cap);
    collect_idents_from_str(node->for_start, names, count, cap);
    collect_idents_from_str(node->for_end, names, count, cap);
    collect_idents_from_str(node->for_step, names, count, cap);
    collect_idents_from_str(node->array_index, names, count, cap);
    collect_used_idents(node->body, names, count, cap, depth + 1);
    collect_used_idents(node->orelse, names, count, cap, depth + 1);
    collect_used_idents(node->else_body, names, count, cap, depth + 1);
    collect_used_idents(node->cases, names, count, cap, depth + 1);
    collect_used_idents(node->args, names, count, cap, depth + 1);
    collect_used_idents(node->params, names, count, cap, depth + 1);
    collect_used_idents(node->next, names, count, cap, depth + 1);
}

int name_in_list(char **names, int count, const char *name) {
    for (int i = 0; i < count; i++) if (names[i] && strcmp(names[i], name) == 0) return 1;
    return 0;
}

ASTNode *parse_function(Lexer *lexer, SymbolTable *table, const char *enclosing_cname) {
    Token kw = lexer_next(lexer); /* 'function' */
    int is_anon = 0;
    Token name = {0};
    if (lexer_peek(lexer).type == TOKEN_LPAREN) {
        /* anonymous function: function(params) { ... } */
        is_anon = 1;
        name.type = TOKEN_IDENT;
        name.line = kw.line;
        name.col = kw.col;
        { char *_s = _ltng_cfmt("__anon_%d", g_anon_count++); free(name.value); name.value = _s ? _s : ltng_strdup(""); }
    } else {
        name = lexer_next(lexer);
        if (!token_is_name(name)) {
            error_state_add(parser_errors, name.line, name.col,
                "Expected function name or '(' after 'function'");
            skip_to_newline(lexer);
            return NULL;
        }
        if (is_ltng_reserved(name.value) || is_ltng_keyword(name.value)) {
            error_state_add(parser_errors, name.line, name.col,
                "Cannot use reserved word as function name");
            skip_to_newline(lexer);
            return NULL;
        }
    }

    char *fname_short = mangle_name_alloc(name.value);
    char *cname = NULL;
    int top_level_named = (!is_anon && !(enclosing_cname && enclosing_cname[0]));
    FuncInfo *sig = NULL;
    if (top_level_named) {
        for (int i = 0; i < g_func_count; i++) {
            if (g_funcs[i].line == name.line && g_funcs[i].col == name.col &&
                strcmp(g_funcs[i].src, name.value) == 0) {
                sig = &g_funcs[i];
                break;
            }
        }
    }
    if (sig) {
        cname = ltng_strdup(sig->name);
    } else if (enclosing_cname && enclosing_cname[0]) {
        cname = _ltng_cfmt("%s__%s", enclosing_cname, fname_short);
    } else {
        cname = ltng_strdup(fname_short);
    }
    /* reject duplicate function definition in same scope (named functions) */
    if (!is_anon && g_program_ref) {
        for (ASTNode *ex = g_program_ref->functions; ex; ex = ex->next) {
            if (strcmp(ex->name, cname) == 0) {
                char *msg = _ltng_cfmt("Function '%s' already defined", name.value);
                error_state_add(parser_errors, name.line, name.col, msg ? msg : "");
                free(msg);
                skip_to_newline(lexer);
                return NULL;
            }
        }
    }
    /* bind short name in enclosing scope (so calls inside it resolve) - named only */
    if (!is_anon && table) symbol_table_add_func(table, name.value, cname, 0);
    /* register lifted C name globally for codegen/prototypes (nested/anon only;
       top-level signatures were already registered by prescan_functions). */
    if (!sig) {
        ensure_func_cap(); if (g_func_count < g_func_cap) {
            FuncInfo *nf = &g_funcs[g_func_count++];
            funcinfo_init(nf);
            free(nf->name); nf->name = ltng_strdup(cname);
            free(nf->src); nf->src = ltng_strdup(name.value);
            nf->line = name.line;
            nf->col = name.col;
        }
    }

    Token lp = lexer_next(lexer);
    if (lp.type != TOKEN_LPAREN) {
        error_state_add(parser_errors, lp.line, lp.col,
            is_anon ? "Expected '(' after 'function'" : "Expected '(' after function name");
        skip_to_newline(lexer);
        return NULL;
    }

    /* Parse parameters */
    ASTNode *params = NULL;
    ASTNode *plast = NULL;
    int pcount = 0;
    int variadic = 0;
    char *variadic_name = NULL;
    /* function body scope: parent is enclosing function scope
       (so sibling nested functions are visible to each other) */
    Scope *func_scope = (Scope *)malloc(sizeof(Scope));
    if (!func_scope) {
        error_state_add(parser_errors, kw.line, kw.col, "Memory allocation failed");
        return NULL;
    }
    scope_init(func_scope, table, 0);

    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
        while (1) {
            Token p = lexer_next(lexer);
            if (p.type == TOKEN_ELLIPSIS) {
                Token rn = lexer_next(lexer);
                if (!token_is_name(rn) || is_ltng_reserved(rn.value)) {
                    error_state_add(parser_errors, rn.line, rn.col,
                        "Expected a valid name for the variadic parameter");
                    skip_to_newline(lexer);
                    free(func_scope);
                    return NULL;
                }
                variadic = 1;
                { free(variadic_name); variadic_name = ltng_strdup(rn.value); }
                char *rm = mangle_name_alloc(rn.value);
                if (ltng_global_let_name_exists(rm)) {
                    error_state_add(parser_errors, rn.line, rn.col, "Cannot redeclare global variable in local scope");
                    free(rm);
                    /* skip rest of params; leave ')' for normal handling */
                    while (lexer_peek(lexer).type != TOKEN_RPAREN && lexer_peek(lexer).type != TOKEN_EOF && lexer_peek(lexer).type != TOKEN_NEWLINE) lexer_next(lexer);
                    goto _func_params_done;
                }
                symbol_table_add_param(func_scope, rm, TYPE_ARRAY);
                int zero_dim = 0;
                symbol_table_set_array_dims(func_scope, rm, 1, &zero_dim);
                if (lexer_peek(lexer).type == TOKEN_COMMA) {
                    error_state_add(parser_errors, rn.line, rn.col,
                        "Variadic parameter must be the last parameter");
                }
                break;
            }
            if (!token_is_name(p)) {
                error_state_add(parser_errors, p.line, p.col,
                    "Expected parameter name");
                skip_to_newline(lexer);
                free(func_scope);
                return NULL;
            }
            if (is_ltng_reserved(p.value)) {
                error_state_add(parser_errors, p.line, p.col,
                    "Cannot use reserved word as parameter name");
                skip_to_newline(lexer);
                free(func_scope);
                return NULL;
            }
            char *pm = mangle_name_alloc(p.value);
            if (ltng_global_let_name_exists(pm)) {
                error_state_add(parser_errors, p.line, p.col, "Cannot redeclare global variable in local scope");
                free(pm);
                while (lexer_peek(lexer).type != TOKEN_RPAREN && lexer_peek(lexer).type != TOKEN_EOF && lexer_peek(lexer).type != TOKEN_NEWLINE) lexer_next(lexer);
                goto _func_params_done;
            }
            symbol_table_add_param(func_scope, pm, TYPE_NUM);
            ASTNode *pn = create_node(NODE_PARAM, pm, "");
            pn->var_type = TYPE_NUM;
            { free(pn->for_var); pn->for_var = ltng_strdup(p.value); }
            pn->has_default = 0;
            { free(pn->value); pn->value = ltng_strdup(""); }
            if (lexer_peek(lexer).type == TOKEN_EQUALS) {
                /* Default parameter value: name = expr */
                lexer_next(lexer); /* = */
                char *defexpr = (char*)malloc(256); int defexpr_cap256 = 256; if(defexpr) defexpr[0]=0;
                VarType dvt = collect_expression(lexer, table, &defexpr, &defexpr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                pn->has_default = 1;
                pn->var_type = dvt;
                { char *_s = _ltng_cfmt("%s", defexpr); free(pn->value); pn->value = _s ? _s : ltng_strdup(""); }
            }
            if (!params) params = plast = pn; else { plast->next = pn; plast = pn; }
            pcount++;
            if (lexer_peek(lexer).type == TOKEN_COMMA) { lexer_next(lexer); continue; }
            break;
        }
    }
_func_params_done:
    /* update metadata on the signature/registration and local binding */
    {
        FuncInfo *fi = sig;
        if (!fi) {
            for (int i = 0; i < g_func_count; i++) {
                if (strcmp(g_funcs[i].name, cname) == 0) { fi = &g_funcs[i]; break; }
            }
        }
        if (fi) {
            fi->param_count = pcount;
            int req = 0;
            int pi = 0;
            for (ASTNode *pp = params; pp; pp = pp->next) {
                if (!pp->has_default) req++;
                {
                    funcinfo_ensure_params(fi, pi + 1);
                    free(fi->param_names[pi]); fi->param_names[pi] = ltng_strdup(pp->for_var);
                    fi->has_default[pi] = pp->has_default;
                    fi->def_type[pi] = pp->has_default ? pp->var_type : TYPE_NULL;
                    pi++;
                }
            }
            fi->required_count = req;
            fi->is_variadic = variadic;
            fi->defined = 1;
        }
    }
    if (!is_anon && table) symbol_table_add_func(table, name.value, cname, pcount);

    Token rp = lexer_next(lexer);
    if (rp.type != TOKEN_RPAREN) {
        error_state_add(parser_errors, rp.line, rp.col,
            "Expected ')' after function parameters");
        skip_to_newline(lexer);
        free(func_scope);
        return NULL;
    }

    /* Optional return type annotation: function f(...) -> int { ... } */
    int has_return_type = 0;
    VarType return_type = TYPE_STRING;
    while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
    if (lexer_peek(lexer).type == TOKEN_ARROW) {
        Token arrow = lexer_next(lexer);
        Token rt = lexer_next(lexer);
        if (rt.type == TOKEN_IDENT && is_return_type_keyword(rt.value)) {
            has_return_type = 1;
            return_type = type_keyword_to_vartype(rt.value);
        } else {
            error_state_add(parser_errors, arrow.line, arrow.col,
                "Expected a return type after '->'");
            skip_to_newline(lexer);
            free(func_scope);
            return NULL;
        }
        while (lexer_peek(lexer).type == TOKEN_NEWLINE) lexer_next(lexer);
    }

    Token lb = lexer_next(lexer);
    while (lb.type == TOKEN_NEWLINE) lb = lexer_next(lexer);
    if (lb.type != TOKEN_LBRACE) {
        error_state_add(parser_errors, lb.line, lb.col,
            "Expected '{' after function header");
        skip_to_newline(lexer);
        free(func_scope);
        return NULL;
    }

    ASTNode *fn = create_node(NODE_FUNCTION, cname, "");
    fn->line = kw.line; fn->col = kw.col;
    if (!is_anon) { free(fn->for_var); fn->for_var = ltng_strdup(name.value); }
    else { free(fn->for_var); fn->for_var = ltng_strdup(""); }
    fn->params = params;
    fn->has_return_type = has_return_type;
    fn->return_type = return_type;
    fn->is_variadic = variadic;
    if (variadic) {
        { free(fn->variadic_name); fn->variadic_name = variadic_name ? ltng_strdup(variadic_name) : ltng_strdup(""); }
    }
    if (sig) {
        sig->has_return_type = has_return_type;
        sig->return_type = return_type;
    }
    char *saved_enc = ltng_strdup(g_enclosing_cname ? g_enclosing_cname : "");
    { free(g_enclosing_cname); g_enclosing_cname = ltng_strdup(cname ? cname : ""); }
    /* Detect params used as arrays in function body (including base). */
    {
        ASTNode *pp_scan = params;
        while (pp_scan) {
            if (pp_scan->for_var[0]) {
                int scan = lexer->current;
                int depth = 1;
                int param_as_array = 0;
                while (scan < lexer->count && depth > 0) {
                    Token t = lexer->tokens[scan];
                    if (t.type == TOKEN_LBRACE) { depth++; scan++; continue; }
                    if (t.type == TOKEN_RBRACE) { depth--; if (depth == 0) break; scan++; continue; }
                    if ((t.type == TOKEN_IDENT || token_is_name(t)) && strcmp(t.value, pp_scan->for_var) == 0) {
                        Token n1 = (scan + 1 < lexer->count) ? lexer->tokens[scan + 1] : t;
                        Token p1 = (scan - 1 >= 0) ? lexer->tokens[scan - 1] : t;
                        if (n1.type == TOKEN_DOT) {
                            Token n2 = (scan + 2 < lexer->count) ? lexer->tokens[scan + 2] : t;
                            Token n3 = (scan + 3 < lexer->count) ? lexer->tokens[scan + 3] : t;
                            if ((n2.type == TOKEN_IDENT || token_is_name(n2)) &&
                                ((strcmp(n2.value,"push")==0||strcmp(n2.value,"pop")==0||strcmp(n2.value,"insert")==0||
                                  strcmp(n2.value,"remove")==0||strcmp(n2.value,"contains")==0||strcmp(n2.value,"indexof")==0||
                                  strcmp(n2.value,"sort")==0||strcmp(n2.value,"reverse")==0||strcmp(n2.value,"copy")==0||
                                  strcmp(n2.value,"slice")==0||strcmp(n2.value,"length")==0) ||
                                 (n3.type == TOKEN_LPAREN && strcmp(pp_scan->for_var, "base") == 0))) {
                                param_as_array = 1; break;
                            }
                        } else if (n1.type == TOKEN_LBRACKET) {
                            param_as_array = 1; break;
                        } else if (p1.type == TOKEN_IN) {
                            param_as_array = 1; break;
                        } else if (n1.type == TOKEN_COMMA || n1.type == TOKEN_RPAREN) {
                            /* param passed as plain arg: check if callee expects array at this position */
                            /* find enclosing call name by scanning backward for ident ( */
                            int bk = scan - 1;
                            /* skip back over previous args to find '(' */
                            int par = 0; int br = 0;
                            while (bk >= 0) {
                                Token bt = lexer->tokens[bk];
                                if (bt.type == TOKEN_RPAREN) par++;
                                else if (bt.type == TOKEN_RBRACKET) br++;
                                else if (bt.type == TOKEN_LBRACKET) { if (br==0) break; br--; }
                                else if (bt.type == TOKEN_LPAREN) {
                                    if (par==0) {
                                        /* bk is '(', bk-1 should be callee name */
                                        Token cn = (bk-1>=0)?lexer->tokens[bk-1]:bt;
                                        if (cn.type == TOKEN_IDENT || token_is_name(cn)) {
                                            /* count arg position */
                                            int argpos = 0; int pp2=0, bb2=0;
                                            for (int k=bk+1; k<scan; k++) {
                                                Token at2 = lexer->tokens[k];
                                                if (at2.type==TOKEN_LPAREN) pp2++;
                                                else if (at2.type==TOKEN_RPAREN){ if(pp2>0) pp2--; }
                                                else if (at2.type==TOKEN_LBRACKET) bb2++;
                                                else if (at2.type==TOKEN_RBRACKET){ if(bb2>0) bb2--; }
                                                else if (at2.type==TOKEN_COMMA && pp2==0 && bb2==0) argpos++;
                                            }
                                            /* lookup callee */
                                            char *_cm = mangle_name_alloc(cn.value);
                                            ASTNode *_cfn = find_function_node_by_cname(_cm);
                                            if (!_cfn) _cfn = find_function_ast_by_name(cn.value);
                                            if (_cfn) {
                                                int _pi2=0; for(ASTNode *_pp2=_cfn->params; _pp2; _pp2=_pp2->next,_pi2++){
                                                    if(_pi2==argpos && _pp2->var_type==TYPE_ARRAY){ param_as_array=1; free(_cm); goto _param_scan_done; }
                                                }
                                            }
                                            /* also check funcinfo mask */
                                            FuncInfo *_cfi = find_funcinfo_by_cname(_cm);
                                            if (!_cfi) { for(int _fi=0;_fi<g_func_count;_fi++){ if(strcmp(g_funcs[_fi].src,cn.value)==0||strcmp(g_funcs[_fi].name,_cm)==0){ _cfi=&g_funcs[_fi]; break; } } }
                                            if (_cfi && argpos>=0 && argpos<32 && (_cfi->array_param_mask & (1u<<argpos))) { param_as_array=1; free(_cm); goto _param_scan_done; }
                                            /* passthrough callee: if result of this call is assigned to a local that is indexed, treat as array */
                                            int _cpt = (_cfi && _cfi->passthrough_param >= 0) ? _cfi->passthrough_param : get_function_passthrough_param(_cm);
                                            if (_cpt < 0) _cpt = get_function_passthrough_param(cn.value);
                                            if (_cpt == argpos) {
                                                /* check if this call is RHS of let X = ... and X is indexed later */
                                                /* pattern: let IDENT = callee( ... param ... ) */
                                                /* easier: look forward from matching ) for nothing special; instead scan whole body for let <name> = <this call pattern> then name[ */
                                                /* conservative: if passthrough call and param used as the passthrough arg, mark param array IF the call result is assigned to a name that is indexed */
                                                /* find let name */
                                                /* scan backward for = then ident then let */
                                                int eq = bk-2;
                                                while (eq>=0 && lexer->tokens[eq].type!=TOKEN_EQUALS && lexer->tokens[eq].type!=TOKEN_NEWLINE && lexer->tokens[eq].type!=TOKEN_LBRACE) eq--;
                                                if (eq>=0 && lexer->tokens[eq].type==TOKEN_EQUALS) {
                                                    Token lhs = (eq-1>=0)?lexer->tokens[eq-1]:bt;
                                                    Token letk = (eq-2>=0)?lexer->tokens[eq-2]:bt;
                                                    if ((lhs.type==TOKEN_IDENT||token_is_name(lhs)) && letk.type==TOKEN_LET) {
                                                        /* check if lhs is indexed anywhere in body */
                                                        int scan2 = lexer->current; int depth2=1;
                                                        while (scan2 < lexer->count && depth2>0) {
                                                            Token tt=lexer->tokens[scan2];
                                                            if (tt.type==TOKEN_LBRACE){depth2++; scan2++; continue;}
                                                            if (tt.type==TOKEN_RBRACE){depth2--; if(depth2==0) break; scan2++; continue;}
                                                            if ((tt.type==TOKEN_IDENT||token_is_name(tt)) && strcmp(tt.value,lhs.value)==0) {
                                                                Token nn1=(scan2+1<lexer->count)?lexer->tokens[scan2+1]:tt;
                                                                if (nn1.type==TOKEN_LBRACKET || nn1.type==TOKEN_DOT) { param_as_array=1; free(_cm); goto _param_scan_done; }
                                                            }
                                                            scan2++;
                                                        }
                                                    }
                                                }
                                            }
                                            free(_cm);
                                        }
                                        break;
                                    }
                                    par--;
                                }
                                bk--;
                            }
                        }
                    }
                    scan++;
                }
                _param_scan_done:
                if (param_as_array) {
                    pp_scan->var_type = TYPE_ARRAY;
                    symbol_table_update(func_scope, pp_scan->name, TYPE_ARRAY);
                    symbol_table_set_array_elem_type(func_scope, pp_scan->name, TYPE_NULL);
                    if (pp_scan == params && strcmp(pp_scan->for_var, "base") == 0)
                        fn->base_is_array = 1;
                }
            }
            pp_scan = pp_scan->next;
        }
    }
    g_in_function++;
    fn->body = parse_block(lexer, func_scope, 0);
    g_in_function--;
    { free(g_enclosing_cname); g_enclosing_cname = saved_enc; }

    /* Compute captures for nested/anonymous functions */
    fn->capture_count = 0;
    if (is_anon || (enclosing_cname && enclosing_cname[0])) {
        char **used = NULL, **locals = NULL;
        int used_n = 0, locals_n = 0, used_cap = 0, locals_cap = 0;
        for (ASTNode *p = fn->params; p; p = p->next) {
            if (p->for_var[0]) add_capture_name(&locals, &locals_n, &locals_cap, p->for_var);
            if (p->name[0]) add_capture_name(&locals, &locals_n, &locals_cap, p->name);
        }
        if (fn->is_variadic && fn->variadic_name && fn->variadic_name[0])
            add_capture_name(&locals, &locals_n, &locals_cap, fn->variadic_name);
        collect_declared_locals(fn->body, &locals, &locals_n, &locals_cap, 0);
        collect_used_idents(fn->body, &used, &used_n, &used_cap, 0);
        for (int i = 0; i < used_n; i++) {
            const char *u = used[i];
            if (!u || name_in_list(locals, locals_n, u)) continue;
            if (strcmp(u,"true")==0||strcmp(u,"false")==0||strcmp(u,"t")==0||strcmp(u,"f")==0) continue;
            if (strcmp(u,"null")==0||strcmp(u,"write")==0||strcmp(u,"read")==0) continue;
            if (strcmp(u,"int")==0||strcmp(u,"float")==0||strcmp(u,"string")==0||strcmp(u,"char")==0||strcmp(u,"bool")==0) continue;
            if (strcmp(u,"if")==0||strcmp(u,"else")==0||strcmp(u,"for")==0||strcmp(u,"while")==0||strcmp(u,"return")==0) continue;
            if (strcmp(u,"let")==0||strcmp(u,"const")==0||strcmp(u,"set")==0||strcmp(u,"function")==0) continue;
            if (strcmp(u,"try")==0||strcmp(u,"catch")==0||strcmp(u,"finally")==0||strcmp(u,"throw")==0) continue;
            if (strcmp(u,"break")==0||strcmp(u,"continue")==0||strcmp(u,"switch")==0||strcmp(u,"case")==0||strcmp(u,"default")==0) continue;
            if (strcmp(u,"and")==0||strcmp(u,"or")==0||strcmp(u,"not")==0||strcmp(u,"in")==0||strcmp(u,"from")==0||strcmp(u,"to")==0||strcmp(u,"step")==0||strcmp(u,"by")==0) continue;
            if (strcmp(u,"exit")==0||strcmp(u,"include")==0) continue;
            if (is_function_name(u)) continue;
            if (u[0] >= '0' && u[0] <= '9') continue;
            char *mangled_u = mangle_name_alloc(u);
            int in_enclosing = 0;
            const char *cap_cname = NULL;
            if (table) {
                for (Scope *s = table; s && !in_enclosing; s = s->parent) {
                    for (int vi = 0; vi < s->count; vi++) {
                        VarEntry *ve = &s->vars[vi];
                        if (strcmp(ve->name, u) == 0 || strcmp(ve->name, mangled_u) == 0 ||
                            strcmp(ve->cname, u) == 0 || strcmp(ve->cname, mangled_u) == 0) {
                            in_enclosing = 1;
                            cap_cname = ve->cname[0] ? ve->cname : ve->name;
                            break;
                        }
                    }
                }
            }
            free(mangled_u);
            if (!in_enclosing || !cap_cname) continue;
            int dup = 0;
            for (int c = 0; c < fn->capture_count; c++) {
                if (fn->captures && fn->captures[c] && strcmp(fn->captures[c], cap_cname) == 0) { dup = 1; break; }
            }
            if (dup) continue;
            char **ncaps = (char**)realloc(fn->captures, (size_t)(fn->capture_count + 1) * sizeof(char*));
            if (!ncaps) continue;
            fn->captures = ncaps;
            fn->captures[fn->capture_count] = ltng_strdup(cap_cname);
            fn->capture_count++;
        }
        for (int i = 0; i < used_n; i++) free(used[i]);
        for (int i = 0; i < locals_n; i++) free(locals[i]);
        free(used); free(locals);
    }

    validate_function_return_types(fn, func_scope);
    free(func_scope);
    /* Propagate inferred return type and object-return schema for unannotated functions. */
    {
        FuncInfo *fi2 = NULL;
        if (sig) fi2 = sig;
        else {
            for (int i = 0; i < g_func_count; i++) {
                if (strcmp(g_funcs[i].name, cname) == 0) { fi2 = &g_funcs[i]; break; }
            }
        }
        if (!fn->has_return_type) {
            int has_ret = 0;
            VarType irt = analyze_function_returns(fn->body, &has_ret);
            if (!has_ret) irt = TYPE_VOID;
            fn->return_type = irt;
            if (fi2) {
                if (!fi2->has_return_type) fi2->return_type = irt;
            }
        }
        if (fi2 && fn->return_obj_base[0] == '\0' && fi2->return_obj_base[0] != '\0') {
            { free(fn->return_obj_base); fn->return_obj_base = ltng_strdup(fi2->return_obj_base); }
        }
        if (fi2 && fi2->return_obj_base[0] == '\0' && fn->return_obj_base[0] != '\0') {
            { free(fi2->return_obj_base); fi2->return_obj_base = ltng_strdup(fn->return_obj_base); }
        }
    }
    (void)kw;
    return fn;
}

static void parse_warn(Lexer *lexer, SymbolTable *table) {
    /* warn(...) - like write but NODE_WARN */
    Token kw = lexer_next(lexer); /* warn */
    Token lparen = lexer_next(lexer);
    if (lparen.type != TOKEN_LPAREN) {
        error_state_add(parser_errors, kw.line, kw.col, "Expected '(' after 'warn'");
        skip_to_newline(lexer);
        return;
    }
    /* parse a single expression arg (simple support) */
    char *expr = (char*)malloc(256); if(expr) expr[0]=0; int cap=256;
    VarType et = collect_expression(lexer, table, &expr, &cap, 1, 0, NULL, NULL, NULL, NULL);
    Token rp = lexer_next(lexer);
    if (rp.type != TOKEN_RPAREN) {
        error_state_add(parser_errors, kw.line, kw.col, "Expected ')' after warn() argument");
        skip_to_newline(lexer); free(expr); return;
    }
    ASTNode *node = create_node(NODE_WARN, "", expr);
    node->var_type = et;
    node->is_expr = 1;
    if (et == TYPE_STRING && expr[0] == '"' ) { node->is_expr = 0; /* literal string */ node->value[0]=0; free(node->value); node->value = ltng_strdup(expr+1); /* strip quotes */ size_t l=strlen(node->value); if(l>0 && node->value[l-1]=='"') node->value[l-1]=0; }
    emit(node);
    free(expr);
}

static void parse_error_call(Lexer *lexer, SymbolTable *table) {
    /* error(msg) or error(type,msg) - throws */
    Token kw = lexer_next(lexer); /* error */
    Token lparen = lexer_next(lexer);
    if (lparen.type != TOKEN_LPAREN) {
        error_state_add(parser_errors, kw.line, kw.col, "Expected '(' after 'error'");
        skip_to_newline(lexer); return;
    }
    char *first = (char*)malloc(256); if(first) first[0]=0; int cap1=256;
    (void)collect_expression(lexer, table, &first, &cap1, 1, 1, NULL, NULL, NULL, NULL);
    char *type_expr = (char*)malloc(256); if(type_expr) type_expr[0]=0;
    char *msg_expr = (char*)malloc(256); if(msg_expr) msg_expr[0]=0;
    if (lexer_peek(lexer).type == TOKEN_COMMA) {
        lexer_next(lexer);
        char *second = (char*)malloc(256); if(second) second[0]=0; int cap2=256;
        VarType st = collect_expression(lexer, table, &second, &cap2, 1, 0, NULL, NULL, NULL, NULL);
        SNPRINTF_FULL(type_expr,(int){0},"%s", first[0]?first:"\"Error\"");
        SNPRINTF_FULL(msg_expr,(int){0},"%s", second[0]?second:"\"\"");
        (void)st;
        free(second);
    } else {
        SNPRINTF_FULL(type_expr,(int){0},"\"Error\"");
        SNPRINTF_FULL(msg_expr,(int){0},"%s", first[0]?first:"\"\"");
    }
    Token rp = lexer_next(lexer);
    if (rp.type != TOKEN_RPAREN) {
        error_state_add(parser_errors, kw.line, kw.col, "Expected ')' after error() argument");
        skip_to_newline(lexer); free(first); free(type_expr); free(msg_expr); return;
    }
    ASTNode *node = create_node(NODE_THROW, type_expr, msg_expr);
    node->line = kw.line; node->col = kw.col;
    node->is_expr = 1;
    node->var_type = TYPE_STRING;
    emit(node);
    free(first); free(type_expr); free(msg_expr);
}

void parse_statement(Lexer *lexer, SymbolTable *table) {
    Token token = lexer_peek(lexer);
    g_stmt_line = token.line;
    g_stmt_col = token.col;
    /* terminal.write/error/warn/read(...) */
    if (token.type == TOKEN_IDENT && strcmp(token.value, "terminal") == 0 && lexer->current + 3 < lexer->count) {
        Token _d1 = lexer->tokens[lexer->current + 1];
        Token _d2 = lexer->tokens[lexer->current + 2];
        Token _d3 = lexer->tokens[lexer->current + 3];
        if (_d1.type == TOKEN_DOT && (_d2.type == TOKEN_IDENT || token_is_name(_d2) || _d2.type == TOKEN_WRITE || _d2.type == TOKEN_READ) && _d3.type == TOKEN_LPAREN) {
            if (strcmp(_d2.value, "write") == 0) { lexer_next(lexer); lexer_next(lexer); parse_write(lexer, table); return; }
            if (strcmp(_d2.value, "warn") == 0)  { lexer_next(lexer); lexer_next(lexer); parse_warn(lexer, table); return; }
            if (strcmp(_d2.value, "error") == 0) { lexer_next(lexer); lexer_next(lexer); parse_error_call(lexer, table); return; }
            if (strcmp(_d2.value, "read") == 0)  { lexer_next(lexer); lexer_next(lexer); parse_read(lexer, table); return; }
        }
    }
    /* error(...) / warn(...) as statement */
    if (token.type == TOKEN_IDENT && (strcmp(token.value, "warn") == 0) &&
        lexer->current + 1 < lexer->count && lexer->tokens[lexer->current + 1].type == TOKEN_LPAREN &&
        !is_function_name_scoped(table, token.value)) {
        parse_warn(lexer, table); return;
    }
    if (token.type == TOKEN_IDENT && (strcmp(token.value, "error") == 0) &&
        lexer->current + 1 < lexer->count && lexer->tokens[lexer->current + 1].type == TOKEN_LPAREN &&
        !is_function_name_scoped(table, token.value)) {
        parse_error_call(lexer, table); return;
    }
    if (token.type == TOKEN_LBRACE) {
        /* Bare block: { ... } introduces a nested scope. */
        lexer_next(lexer); /* consume { */
        ASTNode *node = create_node(NODE_BLOCK, "", "");
        node->line = token.line; node->col = token.col;
        node->body = parse_block(lexer, table, 0);
        emit(node);
        return;
    }
    if (token.type == TOKEN_PLUS_PLUS || token.type == TOKEN_MINUS_MINUS) {
        transform_inc_dec_stmt(lexer, table);
        return;
    }
    if (token.type == TOKEN_IDENT) {
        int saved = lexer->current;
        Token t = lexer_peek(lexer);
        lexer_next(lexer);
        Token t2 = lexer_peek(lexer);
        if (t2.type == TOKEN_PLUS_PLUS || t2.type == TOKEN_MINUS_MINUS) {
            lexer->current = saved;
            transform_inc_dec_stmt(lexer, table);
            return;
        }
        if (t2.type == TOKEN_LPAREN && is_callable_ident(table, t.value)) {
            /* function call statement: name(args) */
            char *fm = ltng_strdup("");
            int fr_pc = -1;
            if (!is_function_name_scoped(table, t.value) &&
                symbol_table_get_func_ref(table, t.value, &fm, &fr_pc)) {
            } else {
                { char *_rn = resolve_func_name(table, t.value);
                  if (_rn) { free(fm); fm = _rn; }
                  else { char *_mn = mangle_name_alloc(t.value); free(fm); fm = _mn; } }
            }
            if (function_first_param_is_base(fm)) {
                error_state_add(parser_errors, t.line, t.col,
                    "function with 'base' parameter must be called with method syntax (receiver.method(args))");
                skip_to_newline(lexer);
                return;
            }
            lexer->current = saved;
            Token fname = lexer_next(lexer); /* consume fname */
            lexer_next(lexer); /* consume ( */
            ASTNode *call = parse_call_node(lexer, table, fname.value, fname.line, fname.col, NULL);
            /* handle chained immediate calls: f()()... */
            if (lexer_peek(lexer).type == TOKEN_LPAREN) {
                char *cexpr = (char*)malloc(256); if(cexpr) cexpr[0]=0; int cexpr_cap = 256;
                build_call_cexpr(call, &cexpr, &cexpr_cap, table);
                while (lexer_peek(lexer).type == TOKEN_LPAREN) {
                    int cline = lexer_peek(lexer).line, ccol = lexer_peek(lexer).col;
                    lexer_next(lexer);
                    ASTNode *args = NULL, *last = NULL;
                    if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                        while (1) {
                            char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                            VarType at = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                            ASTNode *an = create_node(NODE_PARAM, "", arg_expr);
                            an->var_type = at; an->is_expr = 1;
                            an->v_sl=g_expr_sl; an->v_sc=g_expr_sc; an->v_el=g_expr_el; an->v_ec=g_expr_ec;
                            if (!args) args = last = an; else { last->next = an; last = an; }
                            Token sep = lexer_peek(lexer);
                            if (sep.type == TOKEN_COMMA) { lexer_next(lexer); continue; }
                            break;
                        }
                    }
                    if (lexer_peek(lexer).type != TOKEN_RPAREN) { error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' in chained call"); skip_to_newline(lexer); return; }
                    lexer_next(lexer);
                    int argc = 0; for (ASTNode *a = args; a; a = a->next) argc++;
                    char *next_expr = (char*)malloc(256); if(next_expr) next_expr[0]=0; int next_expr_cap = 256; int p = 0;
                    static int _stcid = 0; int cid = _stcid++;
                    STMT_APPEND(next_expr, next_expr_cap, p, "({ char *__ct%d=_ltng_ds_fmt(\"%%s\",%s); const char *__ctr%d=_ltng_v_cstr(__ltng_call_indirect(__ct%d,_ltng_v_null(),%d,%d,%d",
                        cid,cexpr,cid,cid,cline>0?cline:1,ccol>0?ccol:1,argc);
                    /* p grown dynamically */
                    for (ASTNode *a = args; a ; a = a->next) {
                        if (a->var_type == TYPE_STRING && a->value[0] == '"' && strstr(a->value, "{(") != NULL) { STMT_APPEND(next_expr, next_expr_cap, p, ", "); append_arg_expr(&next_expr, &p, &next_expr_cap, a, 0, table); }
                        else if (a->var_type == TYPE_STRING && a->value[0] == '"') STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
                        else if (a->is_variable && a->value[0] != '\0') STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
                        else if ((a->var_type == TYPE_STRING || a->var_type == TYPE_OBJECT) && a->value[0] != '\0') STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(%s)", a->value);
                        else if (a->value[0] == '\0') STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_from_cstr(\"\")");
                        else if (a->var_type == TYPE_INT) STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_int((long long)(%s))", a->value);
                    else if (a->var_type == TYPE_FLOAT) STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_float((double)(%s))", a->value);
                    else STMT_APPEND(next_expr, next_expr_cap, p, ",_ltng_v_num((double)(%s))", a->value);
                        /* p grown dynamically */
                    }
                    STMT_APPEND(next_expr, next_expr_cap, p, ")); free(__ct%d); __ctr%d; })", cid, cid);
                    if (p < next_expr_cap) next_expr[p] = 0;
                    SNPRINTF_FULL(cexpr, (int){0}, "%s", next_expr);
                }
                ASTNode *stmt = create_node(NODE_CALL, "", cexpr);
                stmt->is_expr = 1;
                emit(stmt);
                return;
            }
            emit(call);
            return;
        }
        if (t2.type == TOKEN_DOT) {
            /* Statement-form base-param UDM on object-field array element: x.field[i].method(args) */
            {
                int _ba2_saved = saved;
                Token _ba2_obj = t;
                lexer_next(lexer); /* DOT */
                Token _ba2_field = lexer_next(lexer);
                if (( _ba2_field.type == TOKEN_IDENT || token_is_name(_ba2_field)) && lexer_peek(lexer).type == TOKEN_LBRACKET) {
                    int _ba2_ok = 1; int _ba2_dim = 0;
                    int _ba2_ic = 0, _ba2_ic_cap = 0; char **_ba2_iexprs = NULL;
                    while (_ba2_ok && lexer_peek(lexer).type == TOKEN_LBRACKET) {
                        lexer_next(lexer); /* [ */
                        char *_ix = (char*)malloc(256); int _ixc = 256; if(_ix) _ix[0]=0;
                        collect_expression(lexer, table, &_ix, &_ixc, 1, 0, NULL, NULL, NULL, NULL);
                        if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer); else { _ba2_ok = 0; }
                        if (_ba2_ic >= _ba2_ic_cap) { int _nc = _ba2_ic_cap ? _ba2_ic_cap*2 : 4; char **_nn = (char**)realloc(_ba2_iexprs, _nc*sizeof(char*)); if(_nn){ _ba2_iexprs=_nn; _ba2_ic_cap=_nc; } }
                        if (_ba2_ic < _ba2_ic_cap) _ba2_iexprs[_ba2_ic++] = _ix; else free(_ix);
                        _ba2_dim++;
                    }
                    Token _ba2_mname = {0}; _ba2_mname.type = TOKEN_EOF;
                    if (_ba2_ok && lexer_peek(lexer).type == TOKEN_DOT && lexer->current + 2 < lexer->count) {
                        _ba2_mname = lexer->tokens[lexer->current + 1];
                        Token _ba2_lp = lexer->tokens[lexer->current + 2];
                        if (!(((_ba2_mname.type == TOKEN_IDENT || token_is_name(_ba2_mname))) && _ba2_lp.type == TOKEN_LPAREN)) _ba2_ok = 0;
                    } else { _ba2_ok = 0; }
                    char *_ba2_fm = NULL;
                    if (_ba2_ok) {
                        _ba2_fm = resolve_func_name(table, _ba2_mname.value);
                        if (!_ba2_fm) { char *_mn = mangle_name_alloc(_ba2_mname.value); _ba2_fm = _mn; }
                        if (!_ba2_fm || !function_first_param_is_base(_ba2_fm)) _ba2_ok = 0;
                    }
                    if (_ba2_ok) {
                        lexer->current = _ba2_saved;
                        char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
                        VarType et = collect_expression(lexer, table, &expr, &expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                        static int _ba2_tmpid = 0; _ba2_tmpid++;
                        char *_tmpn = _ltng_cfmt("__ba2_tmp_%d", _ba2_tmpid);
                        char *_tmpm = mangle_name_alloc(_tmpn); free(_tmpn);
                        symbol_table_add(table, _tmpm, et == TYPE_NULL ? TYPE_STRING : et);
                        const char *_tmpc = symbol_table_get_cname(table, _tmpm);
                        ASTNode *_letn = create_node(NODE_LET, _tmpc, expr);
                        _letn->var_type = et == TYPE_NULL ? TYPE_STRING : et;
                        _letn->is_expr = 1;
                        if (et == TYPE_OBJECT) _letn->var_type = TYPE_OBJECT;
                        emit(_letn);
                        char *_objrm = mangle_name_alloc(_ba2_obj.value);
                        const char *_objcn = symbol_table_get_cname(table, _objrm);
                        if (!_objcn || !_objcn[0]) _objcn = _objrm;
                        char *_fv = obj_resolve_field_alloc(_objcn, _ba2_field.value);
                        char *_idx_code = (char*)malloc(256); int _idx_code_cap = 256; int _ipos = 0;
                        if (_idx_code) _idx_code[0] = 0;
                        STMT_APPEND(_idx_code, _idx_code_cap, _ipos, "({ ");
                        for (int _d = 0; _d < _ba2_dim; _d++) {
                            if (_ba2_dim == 1) {
                                STMT_APPEND(_idx_code, _idx_code_cap, _ipos,
                                    "int __i%d = (int)(%s); _ltng_ah *__ah=_ltng_ah_unbox(%s); int __l=__ah?__ah->len:0; __i%d = __i%d > 0 ? __i%d - 1 : __i%d + __l; if(__i%d < 0 || __i%d >= __l) __i%d = __l; ",
                                    _d, _ba2_iexprs[_d], _fv, _d, _d, _d, _d, _d, _d, _d);
                            } else {
                                STMT_APPEND(_idx_code, _idx_code_cap, _ipos,
                                    "int __i%d = (int)(%s); __i%d = __i%d > 0 ? __i%d - 1 : __i%d; ",
                                    _d, _ba2_iexprs[_d], _d, _d, _d, _d);
                            }
                        }
                        STMT_APPEND(_idx_code, _idx_code_cap, _ipos, "int __idx = __i0");
                        for (int _d = 1; _d < _ba2_dim; _d++) {
                            STMT_APPEND(_idx_code, _idx_code_cap, _ipos, "; __idx = __i%d", _d);
                        }
                        STMT_APPEND(_idx_code, _idx_code_cap, _ipos, "; __idx; })");
                        char *_setc;
                        if (et == TYPE_INT || et == TYPE_BOOL)
                            _setc = _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ int __aidx = %s; if(__aidx>=0 && __aidx<__ah->len){ char *__sv=_ltng_ds_fmt(\"%%lld\",(long long)(%s)); _ltng_arr_set_elem_s(__ah->d,__aidx,__sv); free(__sv);} } 0; })", _fv, _idx_code ? _idx_code : "0", _tmpc);
                        else if (et == TYPE_FLOAT || et == TYPE_NUM)
                            _setc = _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ int __aidx = %s; if(__aidx>=0 && __aidx<__ah->len){ char *__sv=_ltng_ds_fmt(\"%%g\",(double)(%s)); _ltng_arr_set_elem_s(__ah->d,__aidx,__sv); free(__sv);} } 0; })", _fv, _idx_code ? _idx_code : "0", _tmpc);
                        else
                            _setc = _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah){ int __aidx = %s; if(__aidx>=0 && __aidx<__ah->len) _ltng_arr_set_elem_s(__ah->d,__aidx,(%s)?(%s):\"\"); } 0; })", _fv, _idx_code ? _idx_code : "0", _tmpc, _tmpc);
                        ASTNode *sn = create_node(NODE_CALL, "", _setc ? _setc : "");
                        sn->is_expr = 1; emit(sn);
                        free(_setc); free(_idx_code); free(_fv); free(_objrm);
                        for (int _bi=0; _bi<_ba2_ic; _bi++) free(_ba2_iexprs[_bi]);
                        free(_ba2_iexprs); free(_ba2_fm);
                        return;
                    }
                    for (int _bi=0; _bi<_ba2_ic; _bi++) free(_ba2_iexprs[_bi]);
                    free(_ba2_iexprs); free(_ba2_fm);
                }
                lexer->current = _ba2_saved;
                lexer_next(lexer); /* ident */
            }
            /* Special: p.lock() / p.unlock() — dtype lock operations.
               These are compile-time only: no runtime code is generated.
               The variable's dtype must not be null. */
            lexer_next(lexer); /* consume DOT */
            Token mname = lexer_next(lexer);
            /* obj.field.arrayMethod(...) where field is TYPE_ARRAY */
            if ((mname.type == TOKEN_IDENT || token_is_name(mname)) && lexer_peek(lexer).type == TOKEN_DOT) {
                int _sd = lexer->current;
                lexer_next(lexer); /* consume DOT */
                Token _m2 = lexer_next(lexer);
                const char *_am2 = ((_m2.type == TOKEN_IDENT || token_is_name(_m2)) ? _m2.value : "");
                int _is_am = (strcmp(_am2,"push")==0||strcmp(_am2,"pop")==0||strcmp(_am2,"insert")==0||
                              strcmp(_am2,"remove")==0||strcmp(_am2,"sort")==0||strcmp(_am2,"reverse")==0||
                              strcmp(_am2,"contains")==0||strcmp(_am2,"indexof")==0);
                if (_is_am && lexer_peek(lexer).type == TOKEN_LPAREN) {
                    char *rm = mangle_name_alloc(t.value);
                    if (symbol_table_has(table, rm)) {
                        const char *cname = symbol_table_get_cname(table, rm);
                        ObjSchema *osc = obj_lookup(cname ? cname : rm);
                        if (!osc) osc = obj_lookup(rm);
                        int _ft = -1; VarType _fet = TYPE_NULL;
                        if (osc) { for(int oi=0;oi<osc->count;oi++){ if(strcmp(osc->fields[oi].name,mname.value)==0){ _ft=osc->fields[oi].type; _fet=osc->fields[oi].array_elem_type; break; } } }
                        if (_ft == TYPE_ARRAY) {
                            lexer_next(lexer); /* consume ( */
                            char *fv = obj_resolve_field_alloc(cname ? cname : rm, mname.value);
                            /* Create temp array, unbox from field */
                            static int _ofam_id = 0; _ofam_id++;
                            char *tmpn = _ltng_cfmt("__ofam%d", _ofam_id);
                            char *tmpm = mangle_name_alloc(tmpn); free(tmpn);
                            symbol_table_add(table, tmpm, TYPE_ARRAY);
                            symbol_table_set_array_elem_type(table, tmpm, _fet);
                            /* let tmpm = fv (fv holds ah handle) */
                            ASTNode *letn = create_node(NODE_LET, symbol_table_get_cname(table, tmpm), fv);
                            letn->var_type = TYPE_ARRAY; letn->is_expr = 1; letn->array_elem_count = 0; letn->is_borrowed = 1;
                            emit(letn);
                            /* Now perform method on tmpm using existing array method logic by simulating */
                            Token cm2 = _m2;
                            int need_lp = 0; /* already consumed */
                            for (;;) {
                                if (need_lp) { lexer_next(lexer); }
                                need_lp = 1;
                                int is_arr = (strcmp(cm2.value,"push")==0||strcmp(cm2.value,"pop")==0||strcmp(cm2.value,"insert")==0||strcmp(cm2.value,"remove")==0||strcmp(cm2.value,"sort")==0||strcmp(cm2.value,"reverse")==0||strcmp(cm2.value,"contains")==0||strcmp(cm2.value,"indexof")==0);
                                if (!is_arr) break;
                                if (strcmp(cm2.value,"push")==0) {
                                    if (lexer_peek(lexer).type == TOKEN_RPAREN) { error_state_add(parser_errors, cm2.line, cm2.col, "push() requires at least one argument"); lexer_next(lexer); }
                                    else {
                                        char *ae = (char*)malloc(256); int ae_cap256 = 256; if(ae)ae[0]=0;
                                        VarType at = collect_expression(lexer, table, &ae, &ae_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                        if (lexer_peek(lexer).type == TOKEN_RPAREN) lexer_next(lexer);
                                        ASTNode *n = create_node(NODE_ARRAY_PUSH, symbol_table_get_cname(table,tmpm), ae);
                                        n->var_type = at; n->is_expr = 1; emit(n);
                                    }
                                } else if (strcmp(cm2.value,"pop")==0) {
                                    if (lexer_peek(lexer).type == TOKEN_RPAREN) { lexer_next(lexer); ASTNode *n = create_node(NODE_ARRAY_POP, symbol_table_get_cname(table,tmpm), ""); n->is_expr=0; emit(n); }
                                    else { char *ie = (char*)malloc(256); int ie_cap256 = 256; if(ie)ie[0]=0; collect_expression(lexer,table,&ie,&ie_cap256,1,0,NULL,NULL,NULL,NULL); if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer); ASTNode *n=create_node(NODE_ARRAY_POP,symbol_table_get_cname(table,tmpm),ie); n->is_expr=1; n->var_type=TYPE_INT; emit(n); }
                                } else if (strcmp(cm2.value,"insert")==0) {
                                    char *ie=(char*)malloc(256); int ie_cap256 = 256; char *ae=(char*)malloc(256); int ae_cap256 = 256; if(ie)ie[0]=0; if(ae)ae[0]=0;
                                    collect_expression(lexer,table,&ie,&ie_cap256,1,1,NULL,NULL,NULL,NULL);
                                    if(lexer_peek(lexer).type==TOKEN_COMMA) lexer_next(lexer);
                                    VarType at=collect_expression(lexer,table,&ae,&ae_cap256,1,0,NULL,NULL,NULL,NULL);
                                    if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    ASTNode *n=create_node(NODE_ARRAY_INSERT,symbol_table_get_cname(table,tmpm),ie); { free(n->array_index); n->array_index = ltng_strdup(ae); } n->var_type=at; n->is_expr=1; emit(n); free(ae);
                                } else if (strcmp(cm2.value,"remove")==0) {
                                    char *ie=(char*)malloc(256); int ie_cap256 = 256; if(ie)ie[0]=0; collect_expression(lexer,table,&ie,&ie_cap256,1,0,NULL,NULL,NULL,NULL);
                                    if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer);
                                    ASTNode *n=create_node(NODE_ARRAY_REMOVE,symbol_table_get_cname(table,tmpm),ie); n->is_expr=1; emit(n);
                                } else if (strcmp(cm2.value,"sort")==0) { if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer); ASTNode *n=create_node(NODE_ARRAY_SORT,symbol_table_get_cname(table,tmpm),""); emit(n); }
                                else if (strcmp(cm2.value,"reverse")==0) { if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer); ASTNode *n=create_node(NODE_ARRAY_REVERSE,symbol_table_get_cname(table,tmpm),""); emit(n); }
                                else if (strcmp(cm2.value,"contains")==0) { char *ae=(char*)malloc(256); int ae_cap256 = 256; if(ae)ae[0]=0; collect_expression(lexer,table,&ae,&ae_cap256,1,0,NULL,NULL,NULL,NULL); if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer); free(ae); }
                                else if (strcmp(cm2.value,"indexof")==0) { char *ae=(char*)malloc(256); int ae_cap256 = 256; if(ae)ae[0]=0; collect_expression(lexer,table,&ae,&ae_cap256,1,0,NULL,NULL,NULL,NULL); if(lexer_peek(lexer).type==TOKEN_RPAREN) lexer_next(lexer); free(ae); }
                                /* chaining */
                                if (lexer_peek(lexer).type == TOKEN_DOT) {
                                    int _sd2 = lexer->current; lexer_next(lexer); Token _nm = lexer_next(lexer);
                                    if ((_nm.type==TOKEN_IDENT||token_is_name(_nm)) && (strcmp(_nm.value,"push")==0||strcmp(_nm.value,"pop")==0||strcmp(_nm.value,"insert")==0||strcmp(_nm.value,"remove")==0||strcmp(_nm.value,"sort")==0||strcmp(_nm.value,"reverse")==0||strcmp(_nm.value,"contains")==0||strcmp(_nm.value,"indexof")==0) && lexer_peek(lexer).type==TOKEN_LPAREN) { lexer_next(lexer); cm2=_nm; need_lp=0; continue; }
                                    lexer->current=_sd2;
                                }
                                break;
                            }
                            /* write back: copy temp array into original ah (keep same handle) */
                            {
                                const char *tc = symbol_table_get_cname(table,tmpm);
                                char *wb = _ltng_cfmt("({ _ltng_ah *__ah=_ltng_ah_unbox(%s); if(__ah && __ah!=%s__ah){ _ltng_arr_copy(%s__ah->d,&__ah->d,&__ah->len,&__ah->cap,%s__ah->len); } else if(!__ah){ char *__nb=_ltng_ah_pack(%s__ah->d,%s__ah->len,%s__ah->cap); _ltng_ds_set(&%s,__nb); } \"\"; })",
                                    fv, tc, tc, tc, tc, tc, tc, fv);
                                ASTNode *sn = create_node(NODE_CALL, "", wb ? wb : "");
                                sn->is_expr = 1; emit(sn); free(wb);
                            }
                            free(fv); free(rm);
                            return;
                        }
                    }
                    free(rm);
                }
                lexer->current = _sd;
            }
            if ((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                strcmp(mname.value, "unset") == 0) {
                if (lexer_peek(lexer).type != TOKEN_LPAREN) {
                    error_state_add(parser_errors, mname.line, mname.col, "Expected '(' after 'unset'");
                    skip_to_newline(lexer);
                    return;
                }
                lexer_next(lexer); /* ( */
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, "Expected ')' with no arguments for 'unset()'");
                    skip_to_newline(lexer);
                    return;
                }
                lexer_next(lexer); /* ) */
                char *rm = mangle_name_alloc(t.value);
                if (!symbol_table_has(table, rm)) {
                    char *errmsg = _ltng_cfmt("Variable '%s' not declared", t.value);
                    error_state_add(parser_errors, t.line, t.col, errmsg ? errmsg : "");
                    free(errmsg);
                    free(rm);
                    return;
                }
                if (symbol_table_is_const(table, rm)) {
                    char *errmsg = _ltng_cfmt("Cannot unset const variable '%s'", t.value);
                    error_state_add(parser_errors, t.line, t.col, errmsg ? errmsg : "");
                    free(errmsg);
                    free(rm);
                    return;
                }
                if (symbol_table_is_param(table, rm)) {
                    char *errmsg = _ltng_cfmt("Cannot unset parameter '%s'", t.value);
                    error_state_add(parser_errors, t.line, t.col, errmsg ? errmsg : "");
                    free(errmsg);
                    free(rm);
                    return;
                }
                {
                    VarType vt = symbol_table_get(table, rm);
                    const char *cname = symbol_table_get_cname(table, rm);
                    ASTNode *un = create_node(NODE_UNSET, cname ? cname : rm, "");
                    un->var_type = vt;
                    emit(un);
                    /* remove from global-let registry (if present) so name can be redeclared */
                    ltng_unregister_global_let_name(rm);
                    /* also remove by cname/source form for safety */
                    ltng_unregister_global_let_name(t.value);
                    ltng_unregister_decl_name(rm);
                    ltng_unset_name_bump(rm);
                    symbol_table_remove(table, rm);
                }
                free(rm);
                return;
            }
            if ((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                (strcmp(mname.value, "lock") == 0 ||
                 strcmp(mname.value, "unlock") == 0)) {
                if (lexer_peek(lexer).type != TOKEN_LPAREN) {
                    char *errmsg = _ltng_cfmt("Expected '(' after '%s'", mname.value);
                    error_state_add(parser_errors, mname.line, mname.col, errmsg ? errmsg : "");
                    free(errmsg);
                    skip_to_newline(lexer);
                    return;
                }
                lexer_next(lexer); /* consume ( */
                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                    char *errmsg = _ltng_cfmt("Expected ')' with no arguments for '%s()'", mname.value);
                    error_state_add(parser_errors, lexer_peek(lexer).line, lexer_peek(lexer).col, errmsg ? errmsg : "");
                    free(errmsg);
                    skip_to_newline(lexer);
                    return;
                }
                lexer_next(lexer); /* consume ) */

                char *rm = mangle_name_alloc(t.value);
                if (!symbol_table_has(table, rm)) {
                    char *errmsg = _ltng_cfmt("Variable '%s' not declared", t.value);
                    error_state_add(parser_errors, t.line, t.col, errmsg ? errmsg : "");
                    free(errmsg);
                    return;
                }
                VarType vt = symbol_table_get(table, rm);
                if (vt == TYPE_NULL) {
                    char *errmsg = _ltng_cfmt("Cannot lock/unlock variable '%s' with null dtype", t.value);
                    error_state_add(parser_errors, t.line, t.col, errmsg ? errmsg : "");
                    free(errmsg);
                    return;
                }
                int want_locked = (strcmp(mname.value, "lock") == 0);
                int already = symbol_table_get_locked(table, rm);
                int had_schema = (!want_locked && symbol_table_get_array_allowed_types(table, rm) != 0);
                if (already == want_locked && !had_schema) {
                    fprintf(stderr, "warning: variable '%s' is already %s\n",
                        t.value, want_locked ? "locked" : "unlocked");
                }
                symbol_table_set_locked(table, rm, want_locked);
                if (!want_locked) {
                    symbol_table_set_array_allowed_types(table, rm, 0);
                    /* Fully unlock: allow mixed element types */
                    if (symbol_table_get(table, rm) == TYPE_ARRAY)
                        symbol_table_set_array_elem_type(table, rm, TYPE_NULL);
                }
                return;
            }
            /* Special: x.push(y) / x.pop() / x.pop(i) / x.insert(i,x) / x.remove(i)
               / x.sort() / x.reverse() / x.contains(x) / x.indexof(x) - array methods.
               These generate AST nodes handled by codegen. Supports method chaining
               on the same array variable as a statement (e.g. a.sort().reverse()). */
            if ((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                (strcmp(mname.value, "push") == 0 ||
                 strcmp(mname.value, "pop") == 0 ||
                 strcmp(mname.value, "insert") == 0 ||
                 strcmp(mname.value, "remove") == 0 ||
                 strcmp(mname.value, "sort") == 0 ||
                 strcmp(mname.value, "reverse") == 0 ||
                 strcmp(mname.value, "contains") == 0 ||
                 strcmp(mname.value, "indexof") == 0)) {

                char *rm = mangle_name_alloc(t.value);
                if (!symbol_table_has(table, rm)) {
                    char *errmsg = _ltng_cfmt("Variable '%s' not declared", t.value);
                    error_state_add(parser_errors, t.line, t.col, errmsg ? errmsg : "");
                    free(errmsg);
                    skip_to_newline(lexer);
                    return;
                }
                VarType vt = symbol_table_get(table, rm);
                if (vt != TYPE_ARRAY) {
                    char *errmsg = _ltng_cfmt("Variable '%s' is not an array", t.value);
                    error_state_add(parser_errors, t.line, t.col, errmsg ? errmsg : "");
                    free(errmsg);
                    skip_to_newline(lexer);
                    return;
                }

                /* Chain loop: handle chained methods on same base variable */
                int need_consume_lparen = 1;
                for (;;) {
                    if (need_consume_lparen) {
                        lexer_next(lexer); /* consume ( */
                    }
                    need_consume_lparen = 1; /* default for array methods */

                    int is_array_method = (strcmp(mname.value, "push") == 0 ||
                                           strcmp(mname.value, "pop") == 0 ||
                                           strcmp(mname.value, "insert") == 0 ||
                                           strcmp(mname.value, "remove") == 0 ||
                                           strcmp(mname.value, "sort") == 0 ||
                                           strcmp(mname.value, "reverse") == 0 ||
                                           strcmp(mname.value, "contains") == 0 ||
                                           strcmp(mname.value, "indexof") == 0);

                    if (is_array_method) {
                        if (strcmp(mname.value, "push") == 0) {
                            /* push(value) */
                            char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                            VarType arg_type = TYPE_NULL;
                            if (lexer_peek(lexer).type == TOKEN_LBRACE) {
                                static int _push_obj_ctr2 = 0;
                                char *_tn = _ltng_cfmt("__push_obj_%d", ++_push_obj_ctr2);
                                char *_tm = mangle_name_alloc(_tn ? _tn : "__push_obj");
                                free(_tn);
                                lexer_next(lexer);
                                parse_object_literal(lexer, table, _tm, 0, 0);
                                const char *_cn = symbol_table_get_cname(table, _tm);
                                SNPRINTF_FULL(arg_expr, (int){0}, "%s", _cn);
                                arg_type = TYPE_OBJECT;
                                free(_tm);
                            } else {
                                arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                            }
                            if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                error_state_add(parser_errors, lexer_peek(lexer).line,
                                    lexer_peek(lexer).col, "Expected ')' after push argument");
                                skip_to_newline(lexer);
                                return;
                            }
                            lexer_next(lexer); /* consume ) */
                            /* Update inferred array element type */
                            {
                                VarType cur_et0 = symbol_table_get_array_elem_type(table, rm);
                                int cur_at0 = symbol_table_get_array_allowed_types(table, rm);
                                if (provably_incompatible_array_elem(cur_et0, cur_at0, symbol_table_get_locked(table, rm), arg_type, arg_expr)) {
                                    error_state_add(parser_errors, mname.line, mname.col, "Incompatible value type for locked array element");
                                    skip_to_newline(lexer); return;
                                }
                                VarType cur_et = cur_et0;
                                VarType new_et = arg_type;
                                if (new_et == TYPE_CHAR || new_et == TYPE_NULL || new_et == TYPE_VOID || new_et == TYPE_STRING)
                                    new_et = TYPE_NULL;
                                /* Keep TYPE_ARRAY/TYPE_OBJECT as trackable elem types for item 18 */
                                if (new_et == TYPE_NULL) cur_et = TYPE_NULL;
                                else if (cur_et == TYPE_NULL) cur_et = new_et;
                                else if (cur_et == new_et) { /* same */ }
                                else if ((cur_et == TYPE_INT || cur_et == TYPE_FLOAT || cur_et == TYPE_NUM) &&
                                         (new_et == TYPE_INT || new_et == TYPE_FLOAT || new_et == TYPE_NUM)) cur_et = TYPE_NUM;
                                else cur_et = TYPE_NULL;
                                symbol_table_set_array_elem_type(table, rm, cur_et);
                            }
                            ASTNode *node = create_node(NODE_ARRAY_PUSH, rm, arg_expr);
                            node->var_type = arg_type;
                            node->is_expr = 1;
                            emit(node);
                        } else if (strcmp(mname.value, "insert") == 0) {
                            /* insert(index, value) */
                            char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256; if(idx_expr) idx_expr[0]=0;
                            collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 1, NULL, NULL, NULL, NULL);
                            if (lexer_peek(lexer).type != TOKEN_COMMA) {
                                error_state_add(parser_errors, lexer_peek(lexer).line,
                                    lexer_peek(lexer).col, "Expected ',' after insert index");
                                skip_to_newline(lexer);
                                return;
                            }
                            lexer_next(lexer); /* consume , */
                            char *arg_expr = (char*)malloc(256); int arg_expr_cap256 = 256; if(arg_expr) arg_expr[0]=0;
                            VarType arg_type = collect_expression(lexer, table, &arg_expr, &arg_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                            if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                error_state_add(parser_errors, lexer_peek(lexer).line,
                                    lexer_peek(lexer).col, "Expected ')' after insert argument");
                                skip_to_newline(lexer);
                                return;
                            }
                            lexer_next(lexer); /* consume ) */
                            /* Update inferred array element type */
                            {
                                VarType cur_et0 = symbol_table_get_array_elem_type(table, rm);
                                int cur_at0 = symbol_table_get_array_allowed_types(table, rm);
                                if (provably_incompatible_array_elem(cur_et0, cur_at0, symbol_table_get_locked(table, rm), arg_type, arg_expr)) {
                                    error_state_add(parser_errors, mname.line, mname.col, "Incompatible value type for locked array element");
                                    skip_to_newline(lexer); return;
                                }
                                VarType cur_et = cur_et0;
                                VarType new_et = arg_type;
                                if (new_et == TYPE_CHAR || new_et == TYPE_NULL || new_et == TYPE_VOID || new_et == TYPE_STRING)
                                    new_et = TYPE_NULL;
                                /* Keep TYPE_ARRAY/TYPE_OBJECT as trackable elem types for item 18 */
                                if (new_et == TYPE_NULL) cur_et = TYPE_NULL;
                                else if (cur_et == TYPE_NULL) cur_et = new_et;
                                else if (cur_et == new_et) { /* same */ }
                                else if ((cur_et == TYPE_INT || cur_et == TYPE_FLOAT || cur_et == TYPE_NUM) &&
                                         (new_et == TYPE_INT || new_et == TYPE_FLOAT || new_et == TYPE_NUM)) cur_et = TYPE_NUM;
                                else cur_et = TYPE_NULL;
                                symbol_table_set_array_elem_type(table, rm, cur_et);
                            }
                            ASTNode *node = create_node(NODE_ARRAY_INSERT, rm, idx_expr);
                            { free(node->array_index); node->array_index = ltng_strdup(arg_expr); }
                            node->var_type = arg_type;
                            node->is_expr = 1;
                            emit(node);
                        } else if (strcmp(mname.value, "remove") == 0) {
                            /* remove(index) */
                            char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256; if(idx_expr) idx_expr[0]=0;
                            collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                            if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                error_state_add(parser_errors, lexer_peek(lexer).line,
                                    lexer_peek(lexer).col, "Expected ')' after remove index");
                                skip_to_newline(lexer);
                                return;
                            }
                            lexer_next(lexer); /* consume ) */
                            ASTNode *node = create_node(NODE_ARRAY_REMOVE, rm, idx_expr);
                            node->var_type = TYPE_STRING;
                            node->is_expr = 1;
                            emit(node);
                        } else if (strcmp(mname.value, "sort") == 0) {
                            /* sort() */
                            if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                error_state_add(parser_errors, lexer_peek(lexer).line,
                                    lexer_peek(lexer).col, "Expected ')' after sort");
                                skip_to_newline(lexer);
                                return;
                            }
                            lexer_next(lexer); /* consume ) */
                            ASTNode *node = create_node(NODE_ARRAY_SORT, rm, "");
                            node->var_type = TYPE_STRING;
                            node->is_expr = 1;
                            emit(node);
                        } else if (strcmp(mname.value, "reverse") == 0) {
                            /* reverse() */
                            if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                error_state_add(parser_errors, lexer_peek(lexer).line,
                                    lexer_peek(lexer).col, "Expected ')' after reverse");
                                skip_to_newline(lexer);
                                return;
                            }
                            lexer_next(lexer); /* consume ) */
                            ASTNode *node = create_node(NODE_ARRAY_REVERSE, rm, "");
                            node->var_type = TYPE_STRING;
                            node->is_expr = 1;
                            emit(node);
                        } else if (strcmp(mname.value, "pop") == 0) {
                            /* pop() or pop(index) */
                            if (lexer_peek(lexer).type == TOKEN_RPAREN) {
                                /* pop() - no args */
                                lexer_next(lexer); /* consume ) */
                                ASTNode *node = create_node(NODE_ARRAY_POP, rm, "");
                                node->var_type = TYPE_STRING;
                                node->is_expr = 1;
                                emit(node);
                            } else {
                                /* pop(index) */
                                char *idx_expr = (char*)malloc(256); int idx_expr_cap256 = 256; if(idx_expr) idx_expr[0]=0;
                                collect_expression(lexer, table, &idx_expr, &idx_expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                if (lexer_peek(lexer).type != TOKEN_RPAREN) {
                                    error_state_add(parser_errors, lexer_peek(lexer).line,
                                        lexer_peek(lexer).col, "Expected ')' after pop index");
                                    skip_to_newline(lexer);
                                    return;
                                }
                                lexer_next(lexer); /* consume ) */
                                ASTNode *node = create_node(NODE_ARRAY_POP, rm, idx_expr);
                                node->var_type = TYPE_STRING;
                                node->is_expr = 1;
                                emit(node);
                            }
                        } else {
                            /* contains / indexof used as statements - result discarded */
                            if (lexer_peek(lexer).type == TOKEN_RPAREN) {
                                lexer_next(lexer); /* consume ) */
                            } else {
                                char *dummy = (char*)malloc(256); int dummy_cap256 = 256; if(dummy) dummy[0]=0;
                                collect_expression(lexer, table, &dummy, &dummy_cap256, 1, 0, NULL, NULL, NULL, NULL);
                                if (lexer_peek(lexer).type == TOKEN_RPAREN) lexer_next(lexer);
                            }
                        }
                    } else if (is_function_name_scoped(table, mname.value)) {
                        /* User-defined method call on same base receiver: at this point '(' already consumed */
                        ASTNode *recv = create_node(NODE_PARAM, "", "");
                        char *rm2 = mangle_name_alloc(t.value);
                        if (symbol_table_has(table, rm2)) {
                            recv->is_variable = 1;
                            { free(recv->value); recv->value = ltng_strdup(rm2); }
                            recv->var_type = symbol_table_get(table, rm2);
                        } else if (symbol_table_has(table, t.value)) {
                            recv->is_variable = 1;
                            { free(recv->value); recv->value = ltng_strdup(t.value); }
                            recv->var_type = symbol_table_get(table, t.value);
                        } else {
                            recv->is_expr = 1;
                            { free(recv->value); recv->value = ltng_strdup(t.value); }
                            recv->var_type = TYPE_NULL;
                        }
                        ASTNode *call = parse_call_node(lexer, table, mname.value, mname.line, mname.col, recv);
                        emit(call);
                        /* parse_call_node consumed closing ')' */
                        need_consume_lparen = 0;
                    } else {
                        error_state_add(parser_errors, mname.line, mname.col, "Unexpected token");
                        skip_to_newline(lexer);
                        return;
                    }

                    /* Method chaining on same base */
                    if (lexer_peek(lexer).type == TOKEN_DOT) {
                        int saved_chain = lexer->current;
                        lexer_next(lexer); /* consume . */
                        Token next_m = lexer_peek(lexer);
                        if (next_m.type == TOKEN_IDENT || token_is_name(next_m)) {
                            lexer_next(lexer); /* consume method name */
                            if (lexer_peek(lexer).type == TOKEN_LPAREN) {
                                int next_is_array = (strcmp(next_m.value, "push") == 0 ||
                                                     strcmp(next_m.value, "pop") == 0 ||
                                                     strcmp(next_m.value, "insert") == 0 ||
                                                     strcmp(next_m.value, "remove") == 0 ||
                                                     strcmp(next_m.value, "sort") == 0 ||
                                                     strcmp(next_m.value, "reverse") == 0 ||
                                                     strcmp(next_m.value, "contains") == 0 ||
                                                     strcmp(next_m.value, "indexof") == 0);
                                if (next_is_array || is_function_name_scoped(table, next_m.value)) {
                                    mname = next_m;
                                    /* For array methods, '(' not yet consumed; for user methods, also not yet consumed here */
                                    need_consume_lparen = 1;
                                    continue;
                                }
                            }
                        }
                        lexer->current = saved_chain;
                    }
                    return;
                }
            }
            if ((mname.type == TOKEN_IDENT || token_is_name(mname)) &&
                lexer_peek(lexer).type == TOKEN_LPAREN &&
                is_function_name_scoped(table, mname.value)) {
                /* User-defined method call(s) with chaining support on same base */
                for (;;) {
                    lexer_next(lexer); /* consume ( */
                    /* build receiver arg */
                    ASTNode *recv = create_node(NODE_PARAM, "", "");
                    char *rm = mangle_name_alloc(t.value);
                    if (symbol_table_has(table, rm)) {
                        recv->is_variable = 1;
                        { free(recv->value); recv->value = ltng_strdup(rm); }
                        recv->var_type = symbol_table_get(table, rm);
                    } else if (symbol_table_has(table, t.value)) {
                        recv->is_variable = 1;
                        { free(recv->value); recv->value = ltng_strdup(t.value); }
                        recv->var_type = symbol_table_get(table, t.value);
                    } else {
                        /* pass as expression/value - best effort */
                        recv->is_expr = 1;
                        { free(recv->value); recv->value = ltng_strdup(t.value); }
                        recv->var_type = TYPE_NULL;
                    }
                    ASTNode *call = parse_call_node(lexer, table, mname.value, mname.line, mname.col, recv);
                    emit(call);

                    /* Chain: .method(...) on same base receiver */
                    if (lexer_peek(lexer).type == TOKEN_DOT) {
                        int saved_chain = lexer->current;
                        lexer_next(lexer); /* consume . */
                        Token next_m = lexer_peek(lexer);
                        if ((next_m.type == TOKEN_IDENT || token_is_name(next_m))) {
                            lexer_next(lexer); /* consume method name */
                            if (lexer_peek(lexer).type == TOKEN_LPAREN) {
                                /* Array method? */
                                if (strcmp(next_m.value, "push") == 0 ||
                                    strcmp(next_m.value, "pop") == 0 ||
                                    strcmp(next_m.value, "insert") == 0 ||
                                    strcmp(next_m.value, "remove") == 0 ||
                                    strcmp(next_m.value, "sort") == 0 ||
                                    strcmp(next_m.value, "reverse") == 0 ||
                                    strcmp(next_m.value, "contains") == 0 ||
                                    strcmp(next_m.value, "indexof") == 0) {
                                    /* Defer to array-method handling is complex here; only support if base is array */
                                    char *rm3 = mangle_name_alloc(t.value);
                                    if (symbol_table_has(table, rm3) && symbol_table_get(table, rm3) == TYPE_ARRAY) {
                                        /* Handle array method inline (simplified: emit via existing logic by reusing loop not easy).
                                           Fallback: not chaining into array method from user-method here except simple cases. */
                                    }
                                }
                                if (is_function_name_scoped(table, next_m.value)) {
                                    mname = next_m;
                                    continue;
                                }
                            }
                        }
                        lexer->current = saved_chain;
                    }
                    return;
                }
            }
        }
        lexer->current = saved;
    }
    if (token.type == TOKEN_IDENT) {
        int saved2 = lexer->current;
        lexer_next(lexer);
        Token t2 = lexer_peek(lexer);
        if (t2.type == TOKEN_LBRACKET) {
            /* Base-param UDM on array element as statement: a[i].method(args)
               Must write back result to the element (statement-form base mutation). */
            {
                int _ba_saved = saved2;
                Token _ba_name = token;
                char *_ba_rm = mangle_name_alloc(_ba_name.value);
                int _ba_is_arr = (symbol_table_has(table, _ba_rm) && symbol_table_get(table, _ba_rm) == TYPE_ARRAY);
                lexer->current = saved2;
                lexer_next(lexer); /* ident */
                int _ba_ok = _ba_is_arr;
                int _ba_dim = 0;
                int _ba_ic = 0, _ba_ic_cap = 0; char **_ba_iexprs = NULL;
                while (_ba_ok && lexer_peek(lexer).type == TOKEN_LBRACKET) {
                    lexer_next(lexer); /* [ */
                    char *_ix = (char*)malloc(256); int _ixc = 256; if(_ix) _ix[0]=0;
                    collect_expression(lexer, table, &_ix, &_ixc, 1, 0, NULL, NULL, NULL, NULL);
                    if (lexer_peek(lexer).type == TOKEN_RBRACKET) lexer_next(lexer);
                    else { _ba_ok = 0; }
                    if (_ba_ic >= _ba_ic_cap) { int _nc = _ba_ic_cap ? _ba_ic_cap*2 : 4; char **_nn = (char**)realloc(_ba_iexprs, _nc*sizeof(char*)); if(_nn){ _ba_iexprs=_nn; _ba_ic_cap=_nc; } }
                    if (_ba_ic < _ba_ic_cap) _ba_iexprs[_ba_ic++] = _ix; else free(_ix);
                    _ba_dim++;
                }
                Token _ba_dot = lexer_peek(lexer);
                Token _ba_mname = {0}; _ba_mname.type = TOKEN_EOF;
                if (_ba_ok && _ba_dot.type == TOKEN_DOT && lexer->current + 2 < lexer->count) {
                    _ba_mname = lexer->tokens[lexer->current + 1];
                    Token _ba_lp = lexer->tokens[lexer->current + 2];
                    if (!(((_ba_mname.type == TOKEN_IDENT || token_is_name(_ba_mname))) && _ba_lp.type == TOKEN_LPAREN)) _ba_ok = 0;
                } else { _ba_ok = 0; }
                char *_ba_fm = NULL;
                if (_ba_ok) {
                    _ba_fm = resolve_func_name(table, _ba_mname.value);
                    if (!_ba_fm) { char *_mn = mangle_name_alloc(_ba_mname.value); _ba_fm = _mn; }
                    if (!_ba_fm || !function_first_param_is_base(_ba_fm)) _ba_ok = 0;
                }
                if (_ba_ok) {
                    lexer->current = _ba_saved;
                    char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
                    VarType et = collect_expression(lexer, table, &expr, &expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
                    static int _ba_tmpid = 0; _ba_tmpid++;
                    char *_tmpn = _ltng_cfmt("__ba_tmp_%d", _ba_tmpid);
                    char *_tmpm = mangle_name_alloc(_tmpn); free(_tmpn);
                    symbol_table_add(table, _tmpm, et == TYPE_NULL ? TYPE_STRING : et);
                    const char *_tmpc = symbol_table_get_cname(table, _tmpm);
                    ASTNode *_letn = create_node(NODE_LET, _tmpc, expr);
                    _letn->var_type = et == TYPE_NULL ? TYPE_STRING : et;
                    _letn->is_expr = 1;
                    if (et == TYPE_OBJECT) _letn->var_type = TYPE_OBJECT;
                    emit(_letn);
                    const char *_acn = symbol_table_get_cname(table, _ba_rm);
                    const char *_acn2 = _acn ? _acn : _ba_rm;
                    int *_ba_dims = NULL; int _ba_dim_count = 0;
                    int _ba_have_dims = symbol_table_get_array_dims(table, _ba_rm, &_ba_dims, &_ba_dim_count);
                    int *_ba_dims2 = _ba_dims; int _ba_own_dims = 0;
                    if (!_ba_have_dims || _ba_dim_count <= 0) {
                        _ba_dim_count = _ba_dim;
                        _ba_dims2 = (int*)malloc(sizeof(int) * (_ba_dim_count > 0 ? _ba_dim_count : 1));
                        if (_ba_dims2) { for(int _d=0;_d<_ba_dim_count;_d++) _ba_dims2[_d]=0; _ba_own_dims = 1; }
                        else { _ba_dims2 = _ba_dims; _ba_dim_count = _ba_dim; }
                    }
                    char *_idx_code = (char*)malloc(256); int _idx_code_cap = 256; int _ipos = 0;
                    if (_idx_code) _idx_code[0] = 0;
                    STMT_APPEND(_idx_code, _idx_code_cap, _ipos, "({ ");
                    for (int _d = 0; _d < _ba_dim; _d++) {
                        if (_ba_dim_count == 1) {
                            STMT_APPEND(_idx_code, _idx_code_cap, _ipos,
                                "int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%s__ah->len); if (__i%d < 0 || __i%d >= %s__ah->len) __i%d = %s__ah->len; ",
                                _d, _ba_iexprs[_d], _d, _d, _d, _d, _d, _acn2, _d, _d, _acn2, _d, _acn2);
                        } else {
                            int _dimv = (_ba_dims2 && _d < _ba_dim_count) ? _ba_dims2[_d] : 0;
                            STMT_APPEND(_idx_code, _idx_code_cap, _ipos,
                                "int __i%d = (int)(%s); if(__i%d==0){ _ltng_throw_value(\"Error\",\"Array index 0 is invalid (1-based indexing)\",0,0); } __i%d = __i%d > 0 ? __i%d - 1 : __i%d + (%d); ",
                                _d, _ba_iexprs[_d], _d, _d, _d, _d, _d, _dimv);
                        }
                    }
                    STMT_APPEND(_idx_code, _idx_code_cap, _ipos, "int __idx = __i0");
                    for (int _d = 1; _d < _ba_dim; _d++) {
                        int _dimv = (_ba_dims2 && _d < _ba_dim_count) ? _ba_dims2[_d] : 0;
                        STMT_APPEND(_idx_code, _idx_code_cap, _ipos, "; __idx = __idx * %d + __i%d", _dimv, _d);
                    }
                    STMT_APPEND(_idx_code, _idx_code_cap, _ipos, "; __idx; })");
                    if (_ba_own_dims) free(_ba_dims2);
                    ASTNode *_setn = create_node(NODE_ARRAY_SET, _acn2, _tmpc ? _tmpc : _tmpm);
                    _setn->array_index = _idx_code ? _idx_code : ltng_strdup(_ba_iexprs[0]);
                    _setn->is_expr = 1;
                    _setn->var_type = (_letn->var_type == TYPE_OBJECT) ? TYPE_STRING : _letn->var_type;
                    emit(_setn);
                    for (int _bi=0; _bi<_ba_ic; _bi++) free(_ba_iexprs[_bi]);
                    free(_ba_iexprs);
                    free(_ba_fm);
                    free(_ba_rm);
                    return;
                }
                for (int _bi=0; _bi<_ba_ic; _bi++) free(_ba_iexprs[_bi]);
                free(_ba_iexprs);
                free(_ba_fm);
                free(_ba_rm);
                lexer->current = _ba_saved;
            }
            /* Parse indexed expression like a[1].push(3) as statement */
            lexer->current = saved2;
            char *expr = (char*)malloc(256); int expr_cap256 = 256; if(expr) expr[0]=0;
            VarType et = collect_expression(lexer, table, &expr, &expr_cap256, 1, 0, NULL, NULL, NULL, NULL);
            ASTNode *node = create_node(NODE_CALL, "", expr);
            node->is_expr = 1;
            node->var_type = et;
            emit(node);
            return;
        }
        lexer->current = saved2;
    }
    if (token.type == TOKEN_WRITE) {
        parse_write(lexer, table);
    } else if (token.type == TOKEN_READ) {
        parse_read(lexer, table);
    } else if (token.type == TOKEN_LET) {
        parse_let(lexer, table);
    } else if (token.type == TOKEN_CONST) {
        parse_const(lexer, table);
    } else if (token.type == TOKEN_SET) {
        parse_set(lexer, table);
    } else if (token.type == TOKEN_EXIT) {
        parse_exit(lexer, table);
    } else if (token.type == TOKEN_RETURN) {
        parse_return(lexer, table);
    } else if (token.type == TOKEN_FUNCTION) {
        /* nested function definition - lifted to top level (allowed in blocks; scope rules apply) */
        if (!g_in_function) {
            /* shouldn't happen from parse_statement at top level, but be safe */
            ASTNode *fn = parse_function(lexer, table, g_enclosing_cname);
            if (fn && g_program_ref) { fn->next = g_program_ref->functions; g_program_ref->functions = fn; }
            return;
        }
        {
            ASTNode *fn = parse_function(lexer, table, g_enclosing_cname);
            if (fn && g_program_ref) { fn->next = g_program_ref->functions; g_program_ref->functions = fn; }
        }
        return;
    } else if (token.type == TOKEN_EXCEPTION) {
        parse_exception_decl(lexer);
        return;
    } else if (token.type == TOKEN_IF) {
        emit(parse_if_core(lexer, table));
    } else if (token.type == TOKEN_WHILE) {
        ASTNode *node = parse_while(lexer, table);
        if (node) emit(node);
    } else if (token.type == TOKEN_DO) {
        ASTNode *node = parse_do_while(lexer, table);
        if (node) emit(node);
    } else if (token.type == TOKEN_FOR) {
        ASTNode *node = parse_for(lexer, table);
        if (node) emit(node);
    } else if (token.type == TOKEN_SWITCH) {
        ASTNode *node = parse_switch(lexer, table);
        if (node) emit(node);
    } else if (token.type == TOKEN_TRY) {
        ASTNode *node = parse_try(lexer, table);
        if (node) emit(node);
    } else if (token.type == TOKEN_THROW) {
        parse_throw(lexer, table);
    } else if (token.type == TOKEN_BREAK) {
        lexer_next(lexer);
        if (g_break_depth <= 0) {
            error_state_add(parser_errors, token.line, token.col,
                "break statement not within a loop");
        } else {
            ASTNode *node = create_node(NODE_BREAK, "", "");
            node->line = token.line; node->col = token.col;
            emit(node);
        }
    } else if (token.type == TOKEN_CONTINUE) {
        lexer_next(lexer);
        if (g_break_depth <= 0) {
            error_state_add(parser_errors, token.line, token.col,
                "continue statement not within a loop");
        } else {
            ASTNode *node = create_node(NODE_CONTINUE, "", "");
            node->line = token.line; node->col = token.col;
            emit(node);
        }
    } else {
        error_state_add(parser_errors, token.line, token.col,
            "Unexpected token");
        skip_to_newline(lexer);
    }
}

/* Skip a default-value expression token range until ',' or ')' at depth 0.
   Returns the index of the separator token (or EOF). */
int skip_default_expr(Lexer *lexer, int start) {
    int i = start, paren = 0, brack = 0, brace = 0;
    while (i < lexer->count) {
        TokenType tt = lexer->tokens[i].type;
        if (tt == TOKEN_NEWLINE) { i++; continue; }
        if (tt == TOKEN_LPAREN) paren++;
        else if (tt == TOKEN_RPAREN) {
            if (paren == 0 && brack == 0 && brace == 0) return i;
            if (paren > 0) paren--;
        } else if (tt == TOKEN_LBRACKET) brack++;
        else if (tt == TOKEN_RBRACKET) { if (brack > 0) brack--; }
        else if (tt == TOKEN_LBRACE) brace++;
        else if (tt == TOKEN_RBRACE) { if (brace > 0) brace--; }
        else if (tt == TOKEN_COMMA && paren == 0 && brack == 0 && brace == 0) return i;
        else if (tt == TOKEN_EOF) return i;
        i++;
    }
    return i;
}

/* Scan the token stream for top-level function signatures. This makes forward
   references aware of defaults, variadic parameters, return annotations, and
   overload arities before any function body is parsed. */
void prescan_functions(Lexer *lexer) {
    int depth = 0;
    for (int i = 0; i < lexer->count; i++) {
        TokenType tt = lexer->tokens[i].type;
        if (tt == TOKEN_LBRACE) { depth++; continue; }
        if (tt == TOKEN_RBRACE) { if (depth > 0) depth--; continue; }
        if (tt != TOKEN_FUNCTION || depth != 0) continue;
        if (i + 2 >= lexer->count) continue;
        Token nm = lexer->tokens[i + 1];
        if (nm.type != TOKEN_IDENT) continue;
        if (lexer->tokens[i + 2].type != TOKEN_LPAREN) continue;
        ensure_func_cap(); if (g_func_count >= g_func_cap) break;

        FuncInfo *fi = &g_funcs[g_func_count];
        funcinfo_init(fi);
        fi->top_level = 1;
        free(fi->src); fi->src = ltng_strdup(nm.value);
        fi->line = nm.line;
        fi->col = nm.col;

        int k = i + 3;
        int pc = 0, req = 0, variadic = 0;
        while (k < lexer->count && lexer->tokens[k].type != TOKEN_RPAREN) {
            if (lexer->tokens[k].type == TOKEN_NEWLINE) { k++; continue; }
            if (lexer->tokens[k].type == TOKEN_ELLIPSIS) {
                variadic = 1;
                k++;
                if (k < lexer->count && lexer->tokens[k].type == TOKEN_IDENT) k++;
                while (k < lexer->count && lexer->tokens[k].type == TOKEN_NEWLINE) k++;
                break;
            }
            if (lexer->tokens[k].type != TOKEN_IDENT) break;
            {
                funcinfo_ensure_params(fi, pc+1);
                int hasdef = 0, ds = -1, de = -1;
                free(fi->param_names[pc]); fi->param_names[pc] = ltng_strdup(lexer->tokens[k].value);
                k++;
                if (k < lexer->count && lexer->tokens[k].type == TOKEN_EQUALS) {
                    hasdef = 1;
                    k++;
                    ds = k;
                    de = skip_default_expr(lexer, k);
                    k = de;
                }
                fi->has_default[pc] = hasdef;
                fi->def_start[pc] = ds;
                fi->def_end[pc] = de;
                fi->def_type[pc] = TYPE_NULL;
                pc++;
                if (!hasdef) req = pc;
            }
            while (k < lexer->count && lexer->tokens[k].type == TOKEN_NEWLINE) k++;
            if (k < lexer->count && lexer->tokens[k].type == TOKEN_COMMA) { k++; continue; }
            break;
        }
        fi->param_count = pc;
        fi->required_count = req;
        fi->is_variadic = variadic;

        while (k < lexer->count && lexer->tokens[k].type == TOKEN_NEWLINE) k++;
        if (k < lexer->count && lexer->tokens[k].type == TOKEN_RPAREN) k++;
        while (k < lexer->count && lexer->tokens[k].type == TOKEN_NEWLINE) k++;
        if (k < lexer->count && lexer->tokens[k].type == TOKEN_ARROW) {
            k++;
            while (k < lexer->count && lexer->tokens[k].type == TOKEN_NEWLINE) k++;
            if (k < lexer->count && lexer->tokens[k].type == TOKEN_IDENT &&
                is_return_type_keyword(lexer->tokens[k].value)) {
                fi->has_return_type = 1;
                fi->return_type = type_keyword_to_vartype(lexer->tokens[k].value);
                k++;
            }
        }
        g_func_count++;
        i = k - 1;
    }

    /* Assign unique emitted C names. Non-overloaded functions keep their
       historical mangled name so existing IR/C output is unchanged. */
    for (int a = 0; a < g_func_count; a++) {
        int group = 0, idx = 0;
        for (int b = 0; b < g_func_count; b++) {
            if (strcmp(g_funcs[a].src, g_funcs[b].src) != 0) continue;
            group++;
            if (b < a) idx++;
        }
        char *mangled = mangle_name_alloc(g_funcs[a].src);
        if (group <= 1) {
            { free(g_funcs[a].name); g_funcs[a].name = ltng_strdup(mangled); }
        } else {
            { char *_s = _ltng_cfmt("%s__ov%d", mangled, idx); free(g_funcs[a].name); g_funcs[a].name = _s ? _s : ltng_strdup(""); }
        }
    }

    /* Reject duplicate overload signatures (same fixed arity and variadic-ness). */
    for (int a = 0; a < g_func_count; a++) {
        for (int b = 0; b < a; b++) {
            if (strcmp(g_funcs[a].src, g_funcs[b].src) != 0) continue;
            if (g_funcs[a].param_count == g_funcs[b].param_count &&
                g_funcs[a].required_count == g_funcs[b].required_count &&
                g_funcs[a].is_variadic == g_funcs[b].is_variadic) {
                char *msg = _ltng_cfmt("Function '%s' with the same parameter list is already defined", g_funcs[a].src);
                error_state_add(parser_errors, g_funcs[a].line, g_funcs[a].col, msg ? msg : "");
                free(msg);
            }
        }
    }
}

Program *parse(Lexer *lexer, ErrorState *errors) {
    parser_errors = errors;
    g_list = NULL;
    g_func_count = 0;
    g_obj_count = 0;
    g_in_function = 0;
    g_in_catch = 0;
    { free(g_enclosing_cname); g_enclosing_cname = ltng_strdup(""); }
    Program *program = (Program *)malloc(sizeof(Program));
    if (!program) {
        fprintf(stderr, "Error: Memory allocation failed\n");
        exit(1);
    }
    program->head = NULL;
    program->functions = NULL;
    program->count = 0;
    scope_init(&program->symbol_table, NULL, 0);
    g_program_ref = program;

    /* Pre-scan top-level function signatures for forward references,
       defaults, variadic parameters, return annotations, and overloading. */
    prescan_functions(lexer);

    while (lexer->current < lexer->count) {
        Token token = lexer_peek(lexer);
        if (token.type == TOKEN_EOF) break;

        if (token.type == TOKEN_NEWLINE) {
            lexer_next(lexer);
            continue;
        }

        if (token.type == TOKEN_RBRACE) {
            error_state_add(parser_errors, token.line, token.col,
                "Unexpected '}'");
            lexer_next(lexer);
            continue;
        }

        if (token.type == TOKEN_FUNCTION) {
            ASTNode *fn = parse_function(lexer, &program->symbol_table, "");
            if (fn) {
                fn->next = program->functions;
                program->functions = fn;
            }
            continue;
        }
        if (token.type == TOKEN_EXCEPTION) {
            parse_exception_decl(lexer);
            continue;
        }

        parse_statement(lexer, &program->symbol_table);
    }

    program->head = reverse_list(g_list);
    g_list = NULL;
    parser_errors = NULL;
    return program;
}

VarType parse_expression_from_string(const char *expr, SymbolTable *table,
                                     char **out, int *out_cap) {
    char *buf = (char*)malloc(256); if(buf) buf[0]=0;
    SNPRINTF_FULL(buf, (int){0}, "%s\n", expr);
    int cap = (out_cap && *out_cap > 0) ? *out_cap : 256;
    if (!out || !*out) { cap = 256; if (out) *out = (char*)malloc(cap); }
    if (!out || !*out) { free(buf); return TYPE_INT; }
    (*out)[0] = '\0';
    for (int attempt = 0; attempt < 8; attempt++) {
        Lexer *tmp_lexer = (Lexer *)malloc(sizeof(Lexer));
        if (!tmp_lexer) { (*out)[0] = '\0'; free(buf); return TYPE_INT; }
        lexer_init(tmp_lexer, buf);
        ErrorState tmp_errors;
        memset(&tmp_errors, 0, sizeof(tmp_errors));
        tmp_errors.filename = ltng_strdup("<expr>");
        lexer_tokenize(tmp_lexer, &tmp_errors);
        ErrorState *target = codegen_get_errors();
        if (!target) target = parser_errors;
        if (!target) target = &tmp_errors;
        ErrorState *saved = parser_errors;
        parser_errors = target;
        VarType result = collect_expression(tmp_lexer, table, out, &cap, 0, 0, NULL, NULL, NULL, NULL);
        parser_errors = saved;
        free(tmp_lexer);
        free(tmp_errors.filename);
        if ((int)strlen(*out) < cap) { if (out_cap) *out_cap = cap; free(buf); return result; }
        cap *= 2;
        char *nb = (char*)realloc(*out, cap);
        if (!nb) { free(buf); return result; }
        *out = nb;
        (*out)[0] = '\0';
    }
    if (out_cap) *out_cap = cap;
    free(buf);
    return TYPE_INT;
}

void free_node_list(ASTNode *node) {
    while (node) {
        ASTNode *next = node->next;
        free_node_list(node->body);
        free_node_list(node->orelse);
        free_node_list(node->cases);
        free_node_list(node->params);
        free_node_list(node->args);
        free(node);
        node = next;
    }
}

void codegen_free(Program *program) {
    if (!program) return;
    free_node_list(program->head);
    free_node_list(program->functions);
    free(program);
}
