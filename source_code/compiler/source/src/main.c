#include "ltng.h"
#include "interp.h"
#include <unistd.h>
#include <sys/stat.h>
#include <libgen.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sys/wait.h>

static int mkdir_p(const char *path) {
    if (!path || !path[0]) return -1;
    size_t len = strlen(path);
    char *tmp = (char*)malloc(len + 1);
    if (!tmp) return -1;
    memcpy(tmp, path, len + 1);
    if (tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) { free(tmp); return -1; }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) { free(tmp); return -1; }
    return 0;
}

static int copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return -1;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return -1; }
    char *buf = (char*)malloc(4096);
    size_t n;
    while ((n = fread(buf, 1, 4096, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { free(buf); fclose(in); fclose(out); return -1; }
    }
    free(buf);
    fclose(in);
    fclose(out);
    return 0;
}

static char *read_file(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        fprintf(stderr, "Error: Cannot open file '%s'\n", path);
        exit(1);
    }

    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    rewind(file);

    char *buffer = (char *)malloc(size + 1);
    if (!buffer) {
        fprintf(stderr, "Error: Memory allocation failed\n");
        fclose(file);
        exit(1);
    }

    size_t read_size = fread(buffer, 1, size, file);
    buffer[read_size] = '\0';
    fclose(file);
    return buffer;
}

static char *get_basename(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) slash = strrchr(path, '\\');
    if (slash) return strdup(slash + 1);
    return strdup(path);
}

static int cmd_exists(const char *cmd) {
    if (!cmd || !cmd[0]) return 0;
    char *q = _ltng_cfmt("command -v %s >/dev/null 2>&1", cmd);
    int rc = system(q);
    free(q);
    return rc == 0;
}

static int file_exec(const char *path) {
    if (!path || !path[0] || access(path, X_OK) != 0) return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISREG(st.st_mode);
}

static char *resolve_cc(const char *argv0) {
    const char *env = getenv("LTNG_CC");
    if (env && env[0]) return strdup(env);
    env = getenv("CC");

    /* Prefer embedded/bundled tcc for native output (no dependency) */
    {
        char tmp[4096];
        const char *a0 = argv0 ? argv0 : "";
        char *copy = strdup(a0);
        char *dir = copy ? dirname(copy) : NULL;
        const char *tcands[] = {
            "/usr/local/lib/bolt/toolchain/bin/tcc",
            "/usr/local/lib/bolt/toolchain/tcc",
            NULL
        };
        if (dir && dir[0]) {
            snprintf(tmp, sizeof(tmp), "%s/toolchain/bin/tcc", dir);
            if (file_exec(tmp)) { free(copy); return strdup(tmp); }
            snprintf(tmp, sizeof(tmp), "%s/../toolchain/bin/tcc", dir);
            if (file_exec(tmp)) { free(copy); return strdup(tmp); }
            snprintf(tmp, sizeof(tmp), "%s/toolchain/tcc", dir);
            if (file_exec(tmp)) { free(copy); return strdup(tmp); }
            snprintf(tmp, sizeof(tmp), "%s/tcc", dir);
            if (file_exec(tmp)) { free(copy); return strdup(tmp); }
        }
        free(copy);
        for (int i=0;tcands[i];i++) {
            if (file_exec(tcands[i])) return strdup(tcands[i]);
        }
    }
    if (cmd_exists("tcc")) return strdup("tcc");

    /* Fallback to system compilers */
    if (cmd_exists("cc")) return strdup("cc");
    if (cmd_exists("gcc")) return strdup("gcc");
    if (cmd_exists("clang")) return strdup("clang");

    if (cmd_exists("zig")) return strdup("zig cc");

    /* Fallback to bundled/internal zig (no system dependency required) */
    {
        char tmp[4096];
        const char *a0 = argv0 ? argv0 : "";
        char *copy = strdup(a0);
        char *dir = copy ? dirname(copy) : NULL;
        const char *cands[] = {
            "/usr/local/lib/bolt/toolchain/zig",
            "/usr/local/lib/bolt/zig",
            "/usr/local/zig/zig",
            NULL
        };
        if (dir && dir[0]) {
            snprintf(tmp, sizeof(tmp), "%s/toolchain/zig", dir);
            if (file_exec(tmp)) { char *r=_ltng_cfmt("%s cc", tmp); free(copy); return r; }
            snprintf(tmp, sizeof(tmp), "%s/../toolchain/zig", dir);
            if (file_exec(tmp)) { char *r=_ltng_cfmt("%s cc", tmp); free(copy); return r; }
            snprintf(tmp, sizeof(tmp), "%s/zig", dir);
            if (file_exec(tmp)) { char *r=_ltng_cfmt("%s cc", tmp); free(copy); return r; }
        }
        free(copy);
        for (int i=0;cands[i];i++) {
            if (file_exec(cands[i])) return _ltng_cfmt("%s cc", cands[i]);
        }
    }

    if (env && env[0]) return strdup(env);
    return strdup("cc");
}

static void run_cmd_capture(const char *cmd, const char *label) {
    FILE *fp = popen(cmd, "r");
    if (!fp) {
        fprintf(stderr, "[%s] failed to run command\n", label);
        return;
    }
    char *buf = (char*)malloc(4096);
    if(!buf){pclose(fp);return;}
    size_t n;
    int any = 0;
    while ((n = fread(buf, 1, 4095, fp)) > 0) {
        buf[n] = '\0';
        for (size_t i = 0; i < n; i++) if (buf[i] == '\r') buf[i] = ' ';
        fprintf(stderr, "%s", buf);
        any = 1;
    }
    free(buf);
    int status = pclose(fp);
    if (status != 0) {
        fprintf(stderr, "[%s] exited with status %d\n", label, status);
    } else if (!any) {
        fprintf(stderr, "[%s] ok\n", label);
    }
}

static void log_stage(const char *stage, const char *msg) {
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char *ts = (char*)malloc(32);
    strftime(ts, 32, "%Y-%m-%d %H:%M:%S", &tm_now);
    fprintf(stderr, "[%s] [%s] %s\n", ts, stage, msg);
    free(ts);
}

int main(int argc, char *argv[]) {
    if (!getenv("LTNG_BOLT")) {
        fprintf(stderr, "Error: lightning compiler must be invoked through bolt\n");
        return 1;
    }
    int debug = 0;
    int check_only = 0;
    int emit_c = 0;
    int run_mode = 0;
    int native_mode = 0;
    char *cc_cmd = NULL;
    int file_arg = 0;
    int out_arg = 0;
    int positional = 0;
    int orig_stdout_fd = -1, orig_stderr_fd = -1, log_fd = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--debug") == 0) {
            debug = 1;
        } else if (strcmp(argv[i], "--check") == 0) {
            check_only = 1;
        } else if (strcmp(argv[i], "--emit-c") == 0) {
            emit_c = 1;
        } else if (strcmp(argv[i], "--run") == 0) {
            run_mode = 1;
        } else if (strcmp(argv[i], "--native") == 0 || strcmp(argv[i], "-n") == 0) {
            native_mode = 1;
        } else if (strcmp(argv[i], "--cc") == 0) {
            if (i + 1 < argc) {
                cc_cmd = argv[++i];
            }
        } else {
            positional++;
            if (positional == 1) file_arg = i;
            else if (positional == 2) out_arg = i;
        }
    }

    if (file_arg == 0) {
        fprintf(stderr, "Usage: ltng [--debug] [--check] [--emit-c] [--run] [-n|--native] [--cc <compiler>] <file.ltng> [output]\n");
        fprintf(stderr, "  Default: interpret source directly (like --run).\n");
        fprintf(stderr, "  --check     Only check for errors, don't compile.\n");
        fprintf(stderr, "  --run       Run source directly (interpreter mode).\n");
        fprintf(stderr, "  -n,--native Compile to a native executable.\n");
        return 1;
    }

    /* Default to interpreter mode unless an explicit compile/output mode is requested. */
    if (!run_mode && !check_only && !emit_c && !native_mode && out_arg == 0) {
        run_mode = 1;
    }

    {
        int cc_owned = 0;
        if (!cc_cmd) { cc_cmd = resolve_cc(argv[0]); cc_owned = 1; }
        else {
            /* normalize "zig" -> "zig cc" */
            size_t l = strlen(cc_cmd);
            if ((l==3 && strcmp(cc_cmd,"zig")==0) || (l>4 && strcmp(cc_cmd+l-4,"/zig")==0)) {
                cc_cmd = _ltng_cfmt("%s cc", cc_cmd);
                cc_owned = 1;
            }
        }
        (void)cc_owned;
    }

    char *base = get_basename(argv[file_arg]);
    char *dot = strrchr(base, '.');
    if (dot) *dot = '\0';

    char *src_copy = strdup(argv[file_arg]);
    char *src_dir = dirname(src_copy);

    char *debug_dir = NULL;
    char *debug_ir = NULL;
    char *debug_c = NULL;
    char *debug_src = NULL;
    char *debug_log = NULL;
    char *debug_compiler_log = NULL;
    FILE *compiler_log_fp = NULL;
    CodegenLog cglog = {0};
    if (debug) {
        debug_dir = _ltng_cfmt("%s/debug/%s", src_dir, base);
        mkdir_p(debug_dir);
        debug_src = _ltng_cfmt("%s/source.ltng", debug_dir);
        debug_ir = _ltng_cfmt("%s/intermediete.ltng_ir", debug_dir);
        debug_c = _ltng_cfmt("%s/emitted.c", debug_dir);
        debug_log = _ltng_cfmt("%s/logs.txt", debug_dir);
        debug_compiler_log = _ltng_cfmt("%s/compiler_log.txt", debug_dir);
        if (debug_src) copy_file(argv[file_arg], debug_src);
        if (debug_compiler_log) compiler_log_fp = fopen(debug_compiler_log, "w");
        if (compiler_log_fp) {
            cglog.file = compiler_log_fp;
            cglog.src_file = argv[file_arg];
            cglog.enabled = 1;
            codegen_set_log(&cglog);
        }
        log_fd = open(debug_log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (log_fd >= 0) {
            orig_stdout_fd = dup(STDOUT_FILENO);
            orig_stderr_fd = dup(STDERR_FILENO);
            dup2(log_fd, STDOUT_FILENO);
            dup2(log_fd, STDERR_FILENO);
            setvbuf(stdout, NULL, _IONBF, 0);
            setvbuf(stderr, NULL, _IONBF, 0);
        }
        log_stage("start", "debug session started");
        fprintf(stderr, "[info] source=%s\n", argv[file_arg]);
        fprintf(stderr, "[info] debug_dir=%s\n", debug_dir);
    }

    if (debug) log_stage("read", "reading source");
    char *source = read_file(argv[file_arg]);

    ErrorState errors;
    error_state_init(&errors, source, argv[file_arg], check_only);

    if (debug) log_stage("lex", "tokenizing");
    Lexer lexer;
    lexer_init(&lexer, source);
    lexer_tokenize(&lexer, &errors);
    

    if (debug) log_stage("parse", "parsing");
    Program *program = parse(&lexer, &errors);

    if (error_state_has_errors(&errors)) {
        error_state_print(&errors);
        free(source);
        codegen_free(program);
        free(src_copy);
        free(base);
    if (compiler_log_fp) { fclose(compiler_log_fp); compiler_log_fp = NULL; codegen_set_log(NULL); }
    if (debug) log_stage("end", "debug session finished");
    if (log_fd >= 0) { fflush(stdout); fflush(stderr); if (orig_stdout_fd>=0) dup2(orig_stdout_fd,STDOUT_FILENO); if (orig_stderr_fd>=0) dup2(orig_stderr_fd,STDERR_FILENO); close(log_fd); if(orig_stdout_fd>=0)close(orig_stdout_fd); if(orig_stderr_fd>=0)close(orig_stderr_fd); log_fd=-1; if (debug && debug_log[0]) { FILE *lf=fopen(debug_log,"r"); if(lf){ char *lbuf = (char*)malloc(4096); size_t ln; while((ln=fread(lbuf,1,4096,lf))>0) fwrite(lbuf,1,ln,stdout); free(lbuf); fclose(lf);} } }
    return 1;
    }

    if (run_mode) {
        /* --run: try tree-walk interpreter first (no compiler, no binary artifact). */
        fflush(stdout); fflush(stderr);
        int _saved_out = dup(STDOUT_FILENO);
        char *_cap_path = _ltng_cfmt("/tmp/opencode/ltng_run_cap_%d_%ld.out", (int)getpid(), (long)time(NULL));
        int _cap_fd = open(_cap_path, O_CREAT|O_TRUNC|O_WRONLY, 0600);
        if (_cap_fd >= 0) { dup2(_cap_fd, STDOUT_FILENO); close(_cap_fd); }
        int irc = ltng_interp_run(program, &errors, source, argv[file_arg]);
        fflush(stdout);
        if (_saved_out >= 0) { dup2(_saved_out, STDOUT_FILENO); close(_saved_out); }
        if (irc != 127) {
            /* replay captured output */
            FILE *_cf = fopen(_cap_path, "rb");
            if (_cf) { char _buf[4096]; size_t _rn; while((_rn=fread(_buf,1,sizeof(_buf),_cf))>0) fwrite(_buf,1,_rn,stdout); fclose(_cf); }
            remove(_cap_path); free(_cap_path);
            free(src_copy);
            free(source);
            codegen_free(program);
            free(base);
            if (compiler_log_fp) { fclose(compiler_log_fp); compiler_log_fp = NULL; codegen_set_log(NULL); }
            if (debug) log_stage("end", "debug session finished");
            if (log_fd >= 0) { fflush(stdout); fflush(stderr); if (orig_stdout_fd>=0) dup2(orig_stdout_fd,STDOUT_FILENO); if (orig_stderr_fd>=0) dup2(orig_stderr_fd,STDERR_FILENO); close(log_fd); if(orig_stdout_fd>=0)close(orig_stdout_fd); if(orig_stderr_fd>=0)close(orig_stderr_fd); log_fd=-1; if (debug && debug_log[0]) { FILE *lf=fopen(debug_log,"r"); if(lf){ char *lbuf = (char*)malloc(4096); size_t ln; while((ln=fread(lbuf,1,4096,lf))>0) fwrite(lbuf,1,ln,stdout); free(lbuf); fclose(lf);} } }
            return irc;
        }
        /* discard captured partial output and fallback */
        remove(_cap_path); free(_cap_path);
        /* Fallback: generate C to compiler stdin (no .c file), compile to temp binary, execute */
        {
            const char *rlog = getenv("LTNG_RUN_LOG");
            if (rlog && rlog[0]) {
                FILE *rf = fopen(rlog, "a");
                if (rf) { fprintf(rf, "FALLBACK: %s\n", argv[file_arg]); fclose(rf); }
            }
        }
        char *run_out = _ltng_cfmt("/tmp/opencode/ltng_run_%d_%ld", (int)getpid(), (long)time(NULL));
        char *run_err = _ltng_cfmt("/tmp/opencode/ltng_run_%d_%ld.err", (int)getpid(), (long)time(NULL));
        const char *wflag = debug ? "" : " -w";
        int is_tcc = (strstr(cc_cmd, "tcc") != NULL);
        const char *staticflag = is_tcc ? "" : " -static";
        char *cmd = _ltng_cfmt("%s -x c%s%s -o \"%s\" - -lm >\"%s\" 2>&1", cc_cmd, staticflag, wflag, run_out, run_err);
        FILE *cc_pipe = popen(cmd, "w");
        if (!cc_pipe) {
            fprintf(stderr, "Error: Cannot invoke C compiler for --run\n");
            free(cmd); free(run_err); free(run_out); free(src_copy); free(source); codegen_free(program); free(base);
            return 1;
        }
        if (debug) log_stage("codegen", "generating C code (--run pipe)");
        codegen(program, &program->symbol_table, cc_pipe, &errors);
        if (debug) log_stage("codegen", "C generation complete (--run pipe)");
        int cc_status = pclose(cc_pipe);
        if (error_state_has_errors(&errors)) {
            error_state_print(&errors);
            remove(run_out); remove(run_err);
            free(cmd); free(run_err); free(run_out); free(src_copy); free(source); codegen_free(program); free(base);
            return 1;
        }
        if (cc_status != 0) {
            FILE *ef = fopen(run_err, "r");
            if (ef) { char buf[1024]; size_t rn; while ((rn=fread(buf,1,sizeof(buf),ef))>0) fwrite(buf,1,rn,stderr); fclose(ef); }
            else fprintf(stderr, "C compiler failed (exit %d) during --run\n", cc_status);
            remove(run_out); remove(run_err);
            free(cmd); free(run_err); free(run_out); free(src_copy); free(source); codegen_free(program); free(base);
            return 1;
        }
        remove(run_err);
        /* execute */
        char *run_cmd = _ltng_cfmt("\"%s\"", run_out);
        int run_rc = system(run_cmd);
        int exit_code = 1;
        if (run_rc == -1) {
            fprintf(stderr, "Error: failed to execute --run binary\n");
            exit_code = 1;
        } else if (WIFEXITED(run_rc)) {
            exit_code = WEXITSTATUS(run_rc);
        } else if (WIFSIGNALED(run_rc)) {
            exit_code = 128 + WTERMSIG(run_rc);
        }
        remove(run_out);
        free(run_cmd); free(cmd); free(run_err); free(run_out);
        free(src_copy); free(source); codegen_free(program); free(base);
        if (compiler_log_fp) { fclose(compiler_log_fp); compiler_log_fp = NULL; codegen_set_log(NULL); }
        if (debug) log_stage("end", "debug session finished");
        if (log_fd >= 0) { fflush(stdout); fflush(stderr); if (orig_stdout_fd>=0) dup2(orig_stdout_fd,STDOUT_FILENO); if (orig_stderr_fd>=0) dup2(orig_stderr_fd,STDERR_FILENO); close(log_fd); if(orig_stdout_fd>=0)close(orig_stdout_fd); if(orig_stderr_fd>=0)close(orig_stderr_fd); log_fd=-1; if (debug && debug_log[0]) { FILE *lf=fopen(debug_log,"r"); if(lf){ char *lbuf = (char*)malloc(4096); size_t ln; while((ln=fread(lbuf,1,4096,lf))>0) fwrite(lbuf,1,ln,stdout); free(lbuf); fclose(lf);} } }
        return exit_code;
    }

    char *ir_path = _ltng_cfmt("%s/%s.ltng_ir", src_dir, base);

    FILE *ir_out = fopen(ir_path, "w");
    if (!ir_out) {
        fprintf(stderr, "Error: Cannot create IR file '%s'\n", ir_path);
        free(src_copy);
        free(source);
        codegen_free(program);
        free(base);
    if (compiler_log_fp) { fclose(compiler_log_fp); compiler_log_fp = NULL; codegen_set_log(NULL); }
    if (debug) log_stage("end", "debug session finished");
    if (log_fd >= 0) { fflush(stdout); fflush(stderr); if (orig_stdout_fd>=0) dup2(orig_stdout_fd,STDOUT_FILENO); if (orig_stderr_fd>=0) dup2(orig_stderr_fd,STDERR_FILENO); close(log_fd); if(orig_stdout_fd>=0)close(orig_stdout_fd); if(orig_stderr_fd>=0)close(orig_stderr_fd); log_fd=-1; if (debug && debug_log[0]) { FILE *lf=fopen(debug_log,"r"); if(lf){ char *lbuf = (char*)malloc(4096); size_t ln; while((ln=fread(lbuf,1,4096,lf))>0) fwrite(lbuf,1,ln,stdout); free(lbuf); fclose(lf);} } }
    return 1;
    }
    if (debug) log_stage("ir", "writing intermediate representation");
    ir_write(program, ir_out);
    fclose(ir_out);
    if (debug && debug_ir[0]) copy_file(ir_path, debug_ir);

    if (check_only) {
        printf("No errors found in '%s'\n", argv[file_arg]);
        if (!debug) remove(ir_path);
        free(src_copy);
        free(source);
        codegen_free(program);
        free(base);
    if (compiler_log_fp) { fclose(compiler_log_fp); compiler_log_fp = NULL; codegen_set_log(NULL); }
    if (debug) log_stage("end", "debug session finished");
    if (log_fd >= 0) { fflush(stdout); fflush(stderr); if (orig_stdout_fd>=0) dup2(orig_stdout_fd,STDOUT_FILENO); if (orig_stderr_fd>=0) dup2(orig_stderr_fd,STDERR_FILENO); close(log_fd); if(orig_stdout_fd>=0)close(orig_stdout_fd); if(orig_stderr_fd>=0)close(orig_stderr_fd); log_fd=-1; if (debug && debug_log[0]) { FILE *lf=fopen(debug_log,"r"); if(lf){ char *lbuf = (char*)malloc(4096); size_t ln; while((ln=fread(lbuf,1,4096,lf))>0) fwrite(lbuf,1,ln,stdout); free(lbuf); fclose(lf);} } }
    return 0;
    }

    char *tmp_c = _ltng_cfmt("/tmp/ltng_%d.c", (int)getpid());
    FILE *out = fopen(tmp_c, "w");
    if (!out) {
        fprintf(stderr, "Error: Cannot create temporary C file\n");
        if (!debug) remove(ir_path);
        free(src_copy);
        free(source);
        codegen_free(program);
        free(base);
    if (compiler_log_fp) { fclose(compiler_log_fp); compiler_log_fp = NULL; codegen_set_log(NULL); }
    if (debug) log_stage("end", "debug session finished");
    if (log_fd >= 0) { fflush(stdout); fflush(stderr); if (orig_stdout_fd>=0) dup2(orig_stdout_fd,STDOUT_FILENO); if (orig_stderr_fd>=0) dup2(orig_stderr_fd,STDERR_FILENO); close(log_fd); if(orig_stdout_fd>=0)close(orig_stdout_fd); if(orig_stderr_fd>=0)close(orig_stderr_fd); log_fd=-1; if (debug && debug_log[0]) { FILE *lf=fopen(debug_log,"r"); if(lf){ char *lbuf = (char*)malloc(4096); size_t ln; while((ln=fread(lbuf,1,4096,lf))>0) fwrite(lbuf,1,ln,stdout); free(lbuf); fclose(lf);} } }
    return 1;
    }

    if (debug) log_stage("codegen", "generating C code");
    codegen(program, &program->symbol_table, out, &errors);
    fclose(out);
    if (debug) log_stage("codegen", "C generation complete");
    if (debug && debug_c[0]) copy_file(tmp_c, debug_c);

    if (error_state_has_errors(&errors)) {
        error_state_print(&errors);
        remove(tmp_c);
        if (!debug) remove(ir_path);
        free(src_copy);
        free(source);
        codegen_free(program);
        free(base);
    if (compiler_log_fp) { fclose(compiler_log_fp); compiler_log_fp = NULL; codegen_set_log(NULL); }
    if (debug) log_stage("end", "debug session finished");
    if (log_fd >= 0) { fflush(stdout); fflush(stderr); if (orig_stdout_fd>=0) dup2(orig_stdout_fd,STDOUT_FILENO); if (orig_stderr_fd>=0) dup2(orig_stderr_fd,STDERR_FILENO); close(log_fd); if(orig_stdout_fd>=0)close(orig_stdout_fd); if(orig_stderr_fd>=0)close(orig_stderr_fd); log_fd=-1; if (debug && debug_log[0]) { FILE *lf=fopen(debug_log,"r"); if(lf){ char *lbuf = (char*)malloc(4096); size_t ln; while((ln=fread(lbuf,1,4096,lf))>0) fwrite(lbuf,1,ln,stdout); free(lbuf); fclose(lf);} } }
    return 1;
    }

    char *output_name;
    if (out_arg > 0) {
        output_name = strdup(argv[out_arg]);
    } else {
        /* Create compiled folder in the directory containing the source file */
        char *compiled_dir = _ltng_cfmt("%s/compiled", src_dir);
        mkdir(compiled_dir, 0755);
        if (emit_c) {
            output_name = _ltng_cfmt("%s/%s.c", compiled_dir, base);
        } else {
            output_name = _ltng_cfmt("%s/%s", compiled_dir, base);
        }
    }

    if (emit_c) {
        /* Copy C to output */
        FILE *cin = fopen(tmp_c, "r");
        FILE *cout = fopen(output_name, "w");
        if (!cin || !cout) {
            fprintf(stderr, "Error: Cannot emit C file\n");
            if (cin) fclose(cin);
            if (cout) fclose(cout);
            remove(tmp_c);
            if (!debug) remove(ir_path);
            free(src_copy);
            free(source);
            codegen_free(program);
            free(base);
            free(output_name);
            if (log_fd >= 0) { fflush(stdout); fflush(stderr); if (orig_stdout_fd>=0) dup2(orig_stdout_fd,STDOUT_FILENO); if (orig_stderr_fd>=0) dup2(orig_stderr_fd,STDERR_FILENO); close(log_fd); if(orig_stdout_fd>=0)close(orig_stdout_fd); if(orig_stderr_fd>=0)close(orig_stderr_fd); }
            return 1;
        }
        char *buf = (char*)malloc(4096);
        size_t n;
        while ((n = fread(buf, 1, 4096, cin)) > 0) {
            fwrite(buf, 1, n, cout);
        }
        fclose(cin);
        fclose(cout);
        remove(tmp_c);
        if (!debug) remove(ir_path);
        if (debug) {
            if (debug_c[0]) copy_file(output_name, debug_c);
            printf("Emitted C '%s' -> '%s'\n", argv[file_arg], output_name);
        }
        free(src_copy);
        free(source);
        codegen_free(program);
        free(base);
        free(output_name);
    if (compiler_log_fp) { fclose(compiler_log_fp); compiler_log_fp = NULL; codegen_set_log(NULL); }
    if (debug) log_stage("end", "debug session finished");
    if (log_fd >= 0) { fflush(stdout); fflush(stderr); if (orig_stdout_fd>=0) dup2(orig_stdout_fd,STDOUT_FILENO); if (orig_stderr_fd>=0) dup2(orig_stderr_fd,STDERR_FILENO); close(log_fd); if(orig_stdout_fd>=0)close(orig_stdout_fd); if(orig_stderr_fd>=0)close(orig_stderr_fd); log_fd=-1; if (debug && debug_log[0]) { FILE *lf=fopen(debug_log,"r"); if(lf){ char *lbuf = (char*)malloc(4096); size_t ln; while((ln=fread(lbuf,1,4096,lf))>0) fwrite(lbuf,1,ln,stdout); free(lbuf); fclose(lf);} } }
    return 0;
    }

    int is_tcc = (strstr(cc_cmd, "tcc") != NULL);
    const char *staticflag = is_tcc ? "" : " -static";
    char *cmd = debug
        ? _ltng_cfmt("%s%s -o \"%s\" \"%s\" -lm 2>&1", cc_cmd, staticflag, output_name, tmp_c)
        : _ltng_cfmt("%s -w%s -o \"%s\" \"%s\" -lm 2>&1", cc_cmd, staticflag, output_name, tmp_c);

    if (debug) log_stage("cc", "invoking C compiler");
    /* Run compiler and capture output */
    FILE *cfp = popen(cmd, "r");
    if (!cfp) {
        fprintf(stderr, "Error: Cannot run C compiler\n");
        remove(tmp_c);
        if (!debug) remove(ir_path);
        free(src_copy);
        free(source);
        codegen_free(program);
        free(base);
        free(output_name);
    if (compiler_log_fp) { fclose(compiler_log_fp); compiler_log_fp = NULL; codegen_set_log(NULL); }
    if (debug) log_stage("end", "debug session finished");
    if (log_fd >= 0) { fflush(stdout); fflush(stderr); if (orig_stdout_fd>=0) dup2(orig_stdout_fd,STDOUT_FILENO); if (orig_stderr_fd>=0) dup2(orig_stderr_fd,STDERR_FILENO); close(log_fd); if(orig_stdout_fd>=0)close(orig_stdout_fd); if(orig_stderr_fd>=0)close(orig_stderr_fd); log_fd=-1; if (debug && debug_log[0]) { FILE *lf=fopen(debug_log,"r"); if(lf){ char *lbuf = (char*)malloc(4096); size_t ln; while((ln=fread(lbuf,1,4096,lf))>0) fwrite(lbuf,1,ln,stdout); free(lbuf); fclose(lf);} } }
    return 1;
    }

    /* Read compiler output */
    size_t compiler_err_cap = 4096, compiler_err_len = 0;
    char *compiler_err = (char*)calloc(1, compiler_err_cap);
    char *buf = (char*)malloc(4096);
    size_t n;
    while ((n = fread(buf, 1, 4096 - 1, cfp)) > 0) {
        buf[n] = '\0';
        for (size_t i = 0; i < n; i++) {
            if (buf[i] == '\r') buf[i] = ' ';
        }
        size_t need = compiler_err_len + n + 1;
        if (need > compiler_err_cap) {
            while (compiler_err_cap < need) compiler_err_cap *= 2;
            char *nc2 = (char*)realloc(compiler_err, compiler_err_cap);
            if (!nc2) break;
            compiler_err = nc2;
        }
        memcpy(compiler_err + compiler_err_len, buf, n);
        compiler_err_len += n;
        compiler_err[compiler_err_len] = '\0';
    }
    int compiler_exit = pclose(cfp);
    free(buf);

    if (debug) {
        fprintf(stderr, "C compiler command: %s\n", cmd);
        if (strlen(compiler_err) > 0) {
            fprintf(stderr, "C compiler output:\n%s\n", compiler_err);
        }
        if (compiler_exit == 0) {
            printf("Compiled '%s' -> '%s'\n", argv[file_arg], output_name);
            /* generate debug artifacts: binary, object, assembly */
            char *dbg_bin=_ltng_cfmt("%s/%s", debug_dir, base);
            char *dbg_obj=_ltng_cfmt("%s/%s.o", debug_dir, base);
            char *dbg_asm=_ltng_cfmt("%s/%s.s", debug_dir, base);
            if(!dbg_bin||!dbg_obj||!dbg_asm){free(dbg_bin);free(dbg_obj);free(dbg_asm);} else {
            copy_file(output_name, dbg_bin);
            chmod(dbg_bin, 0755);
            char *cmd2 = _ltng_cfmt("%s -c -o \"%s\" \"%s\" 2>&1", cc_cmd, dbg_obj, tmp_c);
            if (cmd2) { run_cmd_capture(cmd2, "C compiler (object)"); free(cmd2); }
            cmd2 = _ltng_cfmt("%s -S -o \"%s\" \"%s\" 2>&1", cc_cmd, dbg_asm, tmp_c);
            if (cmd2) { run_cmd_capture(cmd2, "C compiler (assembly)"); free(cmd2); }
            cmd2 = _ltng_cfmt("%s -g -O0 -o \"%s.dbg\" \"%s\" 2>&1", cc_cmd, dbg_bin, tmp_c);
            if (cmd2) { run_cmd_capture(cmd2, "C compiler (debug-symbol binary)"); free(cmd2); }
            free(dbg_bin); free(dbg_obj); free(dbg_asm);
            }
        }
    } else {
        /* Hide C compiler errors unless --debug */
        if (compiler_exit != 0 && strlen(compiler_err) > 0) {
            fprintf(stderr, "Error: internal error occured\n");
        } else if (compiler_exit != 0) {
            fprintf(stderr, "Error: C compilation failed\n");
        }
    }

    remove(tmp_c);

    if (compiler_exit == 0 && !debug) {
        remove(ir_path);
    }

    int rc = (compiler_exit == 0) ? 0 : 1;

    if (compiler_log_fp) { fclose(compiler_log_fp); compiler_log_fp = NULL; codegen_set_log(NULL); }
    if (debug) log_stage("end", "debug session finished");
    if (log_fd >= 0) { fflush(stdout); fflush(stderr); if (orig_stdout_fd>=0) dup2(orig_stdout_fd,STDOUT_FILENO); if (orig_stderr_fd>=0) dup2(orig_stderr_fd,STDERR_FILENO); close(log_fd); if(orig_stdout_fd>=0)close(orig_stdout_fd); if(orig_stderr_fd>=0)close(orig_stderr_fd); log_fd=-1; if (debug && debug_log[0]) { FILE *lf=fopen(debug_log,"r"); if(lf){ char *lbuf = (char*)malloc(4096); size_t ln; while((ln=fread(lbuf,1,4096,lf))>0) fwrite(lbuf,1,ln,stdout); free(lbuf); fclose(lf);} } }

    free(compiler_err);
    free(cmd);
    free(tmp_c);
    free(ir_path);
    free(debug_dir);
    free(debug_log);
    free(src_copy);
    free(source);
    codegen_free(program);
    free(base);
    free(output_name);
    return rc;
}
