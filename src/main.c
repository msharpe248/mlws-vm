/* main.c - the `mlwsvm` command line: run, debug, top, asm, dis, test, doc, ext,
 * lib, opt, bindgen, fuzz and version. */
#include "asm/asm.h"
#include "core/disasm.h"
#include "core/version.h"
#include "loader/bundle.h"
#include "platform/platform.h"
#include "tools/tools.h"
#include "vm/run.h"

static Bundle *g_bundle; /* the program in this executable, or NULL */

static void usage(FILE *f) {
    fputs("usage: mlwsvm <command> [options]\n"
          "\n"
          "commands:\n"
          "  run   [-L dir] [options] file.(masm|mlwso) [args...] [--also file [args...]]...\n"
          "                                        run a program's main (args: os.args); each --also starts\n"
          "                                        another program in the same VM, and the run ends with the last\n"
          "        --stats                         resource summary on exit\n"
          "        --profile [--flame FILE]        hot functions, lines and opcodes; collapsed stacks\n"
          "        --trace FILE|- [--trace-limit N] log every instruction\n"
          "        --monitor [HOST:]PORT [--hold]  serve the web dashboard and /api while running\n"
          "        --monitor-actions               and allow actions (kill, send, reload, purge), to an admin's\n"
          "                                        key (printed; or $MLWSVM_MONITOR_TOKEN)\n"
          "        --monitor-tokens FILE           the keys that may read or act (mlwsvm token); every\n"
          "                                        request then needs one\n"
          "        --monitor-cert FILE --monitor-key FILE   serve it over TLS (HTTPS)\n"
          "        --gc-stress                     collect garbage at every allocation (VM testing)\n"
          "        --gc-verify                     check each minor collection against the whole heap (VM testing)\n"
          "        --unsafe-native                 load native code without the trust checks (development)\n"
          "        --no-cache                      assemble .masm files afresh (or MLWSVM_NO_CACHE=1)\n"
          "      VM options (also for test, debug, dap, bundle; or MLWSVM_<NAME>, e.g. MLWSVM_MAX_FRAMES=500000):\n"
          "        --threads N                     worker threads (default: one per core)\n"
          "        --stack-words N                 data stack per process, in 8-byte words (131072)\n"
          "        --max-frames N                  call depth limit (100000)\n"
          "        --slice N                       time slice, in instructions (2000)\n"
          "        --gc-min BYTES                  young generation to start with (64K)\n"
          "        --quota heap=B,raw=B,mailbox=N,insns=N,foreign=N,os=N   starting limits for every process\n"
          "        --cap read=DIR,connect=H:P,...  what the program may reach (none: nothing); docs/STDLIB.md\n"
          "        --ext-path DIR[:DIR]            trusted extension directories, before lib/ext\n"
          "        --lib-path DIR[:DIR]            more directories to find imports in (as -L DIR)\n"
          "        --opt LIST                      optimize every module as it loads: a level 0-3, or passes\n"
          "                                        (docs/OPTIMIZER.md; e.g. 2, 3,-inline, fold,dce)\n"
          "        --opt-report FILE|-             what the optimizer did, written when the run ends\n"
          "        --jit off|on|all                machine code for hot functions (on), or for every\n"
          "                                        function and block (all: a test); docs/JIT.md\n"
          "        --jit-hot N                     calls or loop iterations before compiling (1000)\n"
          "        --jit-report FILE|-             what the JIT did, written when the run ends\n"
          "  debug [-L dir] [VM options] file.(masm|mlwso)   interactive debugger (type 'help')\n"
          "  top   [https://]HOST:PORT [--ca FILE] [--token KEY] [--once]   live process table of a VM run\n"
          "                                        with --monitor; --log: follow its log instead\n"
          "  token new --label L [--scope read|admin] [--file F] | revoke --label L --file F | list --file F\n"
          "                                        the monitor's keys: a token, its hash into a tokens file\n"
          "  names [--port N]                      the name service for nodes, by which they connect by name\n"
          "                                        (as Erlang's epmd: one per machine; port 4368)\n"
          "  serve --programs DIR [--monitor [HOST:]PORT] [--monitor-tokens F] [--monitor-cert F --monitor-key F]\n"
          "        [VM options]\n"
          "                                        a VM that stays up, starting programs from DIR when its\n"
          "                                        monitor is asked to (the token printed; 127.0.0.1:7070)\n"
          , f);
    fputs("  asm  [-L dir] [-o out.mlwso] [-E] [-W] file.masm              assemble (-E: preprocess only;\n"
          "                                                                -W: warn of likely mistakes)\n"
          "  dis  [-L dir] file.(masm|mlwso)                               disassemble\n"
          "  test [-L dir] [-v] [VM options] [paths...]                  run assembly tests (default: tests/)\n"
          "  doc  isa|natives [-o file]                                  generate reference docs\n"
          "  ext  list|install|remove|allow-ffi|deny-ffi [--dir D] ...  manage trusted native code\n"
          "  lib  build DIR [-o FILE] | info FILE.mlwsl | list           library archives\n",
          f);
    fputs("  dap  [-L dir] [VM options]            a debugger for editors: the Debug Adapter Protocol on stdin and stdout\n"
          "  bundle [-L dir] [-o out] [--with MODULE]... [VM options] file.(masm|mlwso)\n"
          "                                        one executable: this mlwsvm, the program and all it imports\n"
          "  opt  [-L dir] [-O0|-O1|-O2|-O3] [--passes LIST] [-o out.mlwso] [-S] [--report FILE|-] [-v] file.(masm|mlwso)\n"
          "                                        optimize a module, with a report (--list: the passes)\n"
          "  bindgen [-l LIB] [-p PREFIX] [-o OUT] [--all] header.h       FFI declarations from a C header (clang)\n"
          "  fuzz [-n N | --time S] [--seed S] [-j N] [--modes LIST] [--vm PATH] [--out DIR]\n"
          "                                        run random programs in every mode against the interpreter\n"
          "                                        (--emit SEED, --reduce FILE, --list: the modes)\n"
          "  version\n"
          "\n"
          "Libraries are searched in: the program's directory, -L dirs, $MLWSVM_PATH, and lib/\n"
          "next to the mlwsvm executable. MLWSVM_GC_STRESS=1 collects garbage at every\n"
          "instruction boundary after an allocation, and MLWSVM_NO_SLABS=1 allocates\n"
          "every object with malloc (both for testing the VM).\n",
          f);
}

static ToolEnv g_env;
static char *g_exe_lib;
static VEC(char *) g_mlwsvm_path; /* $MLWSVM_PATH: searched after the -L directories */

void tool_env_libpaths(const ToolEnv *env, VM *vm) {
    for (size_t i = 0; i < env->libpaths.n; i++) vm_add_libpath(vm, env->libpaths.v[i]);
    if (env->ext_dir) VEC_PUSH(vm->ext_paths, xstrdup(env->ext_dir)); /* searched last */
}

bool tool_env_options(const ToolEnv *env, VM *vm, MlwsError *err) {
    const char *eo = getenv("MLWSVM_OPT");
    if (eo && *eo && !vm_set_option(vm, "opt", "0", err)) return false;
    for (size_t i = 0; i + 1 < env->vmopts.n; i += 2)
        if (!vm_set_option(vm, env->vmopts.v[i], env->vmopts.v[i + 1], err)) return false;
    return true;
}

/* Remove VM options (`--max-frames 500000`) from argv, wherever they are,
 * into g_env.vmopts: the new argc, or -1 if one has no value. */
static int take_vm_opts(int argc, char **argv, const char *cmd) {
    int j = 0;
    for (int i = 0; i < argc; i++) {
        if (strncmp(argv[i], "--", 2) || !vm_option_known(argv[i] + 2)) {
            argv[j++] = argv[i];
            continue;
        }
        if (i + 1 >= argc) {
            fprintf(stderr, "mlwsvm %s: %s needs a value\n", cmd, argv[i]);
            return -1;
        }
        VEC_PUSH(g_env.vmopts, xstrdup(argv[i] + 2));
        VEC_PUSH(g_env.vmopts, xstrdup(argv[++i]));
    }
    return j;
}

static void env_init(const char *argv0) {
    const char *mp = getenv("MLWSVM_PATH");
    if (mp && *mp) {
        char sep = plat_path_sep();
        const char *s = mp;
        while (*s) {
            const char *e = strchr(s, sep);
            size_t n = e ? (size_t)(e - s) : strlen(s);
            if (n) VEC_PUSH(g_mlwsvm_path, xstrndup(s, n));
            s += n + (e ? 1 : 0);
        }
    }
    char *exe = plat_exe_path(argv0);
    g_env.exe = exe;
    if (exe) {
        char *dir = path_dirname(exe);
        char *lib = path_join(dir, "lib");
        if (!plat_is_dir(lib)) {
            free(lib);
            char *up = path_join(dir, "../lib");
            lib = plat_realpath(up);
            free(up);
        }
        if (lib && plat_is_dir(lib)) {
            g_exe_lib = lib;
            g_env.ext_dir = path_join(lib, "ext");
        } else {
            free(lib);
        }
        free(dir);
    }
}

/* A -L option at argv[*i] (`-L dir` or `-Ldir`) goes into g_env: true if it
 * was one (*i is then at its last word). */
static bool take_lib_opt(int argc, char **argv, int *i) {
    if (!strcmp(argv[*i], "-L") && *i + 1 < argc) VEC_PUSH(g_env.libpaths, xstrdup(argv[++*i]));
    else if (!strncmp(argv[*i], "-L", 2) && argv[*i][2]) VEC_PUSH(g_env.libpaths, xstrdup(argv[*i] + 2));
    else return false;
    return true;
}

/* Remove -L options from argv (they may appear anywhere) into g_env. `run`
 * takes its own, before the program file: what follows the file is the
 * program's (os.args). */
static int take_lib_opts(int argc, char **argv, bool run) {
    int j = 0;
    for (int i = 0; i < argc; i++)
        if (run || !take_lib_opt(argc, argv, &i)) argv[j++] = argv[i];
    return j;
}

/* After the -L directories: $MLWSVM_PATH, then lib/ next to the executable. */
static void finish_libpaths(void) {
    for (size_t i = 0; i < g_mlwsvm_path.n; i++) VEC_PUSH(g_env.libpaths, g_mlwsvm_path.v[i]);
    VEC_FREE(g_mlwsvm_path);
    if (g_exe_lib) VEC_PUSH(g_env.libpaths, xstrdup(g_exe_lib));
}

static void print_error(const MlwsError *e) {
    fflush(stdout);
    fprintf(stderr, "error[%s]: %s\n", e->code, e->msg);
}

static int cmd_run(int argc, char **argv) {
    const char *file = NULL;
    bool stats = false, gc_stress = false, gc_verify = false, profile = false, hold = false, unsafe_native = false, no_cache = false;
    bool actions = false;
    const char *trace = NULL, *flame = NULL, *monitor = NULL, *mcert = NULL, *mkey = NULL, *mtokens = NULL;
    uint64_t trace_limit = 0;
    VEC(const char *) opts = {0}; /* VM options: name, value pairs */
    char **prog_argv = NULL;
    int prog_argc = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--stats")) stats = true;
        else if (!strcmp(argv[i], "--profile")) profile = true;
        else if (!strcmp(argv[i], "--hold")) hold = true;
        else if (!strcmp(argv[i], "--flame") && i + 1 < argc) flame = argv[++i], profile = true;
        else if (!strcmp(argv[i], "--trace") && i + 1 < argc) trace = argv[++i];
        else if (!strcmp(argv[i], "--trace-limit") && i + 1 < argc) trace_limit = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--monitor") && i + 1 < argc) monitor = argv[++i];
        else if (!strcmp(argv[i], "--monitor-actions")) actions = true;
        else if (!strcmp(argv[i], "--monitor-tokens") && i + 1 < argc) mtokens = argv[++i];
        else if (!strcmp(argv[i], "--monitor-cert") && i + 1 < argc) mcert = argv[++i];
        else if (!strcmp(argv[i], "--monitor-key") && i + 1 < argc) mkey = argv[++i];
        else if (!strcmp(argv[i], "--gc-stress")) gc_stress = true;
        else if (!strcmp(argv[i], "--gc-verify")) gc_verify = true;
        else if (!strcmp(argv[i], "--unsafe-native")) unsafe_native = true;
        else if (!strcmp(argv[i], "--no-cache")) no_cache = true;
        else if (take_lib_opt(argc, argv, &i)) continue;
        else if (!strncmp(argv[i], "--", 2) && vm_option_known(argv[i] + 2)) {
            if (i + 1 >= argc) {
                fprintf(stderr, "mlwsvm run: %s needs a value\n", argv[i]);
                VEC_FREE(opts);
                return 2;
            }
            VEC_PUSH(opts, argv[i] + 2);
            VEC_PUSH(opts, argv[++i]);
        } else if (!file) {
            file = argv[i];
            prog_argv = argv + i + 1; /* everything after the file belongs to the program (os.args) */
            prog_argc = argc - i - 1;
            break;
        } else {
            fprintf(stderr, "mlwsvm run: unexpected argument '%s'\n", argv[i]);
            VEC_FREE(opts);
            return 2;
        }
    }
    if (!file) {
        usage(stderr);
        VEC_FREE(opts);
        return 2;
    }
    finish_libpaths();
    VM *vm = vm_new();
    for (size_t i = 0; i < opts.n; i += 2) {
        MlwsError err;
        if (!vm_set_option(vm, opts.v[i], opts.v[i + 1], &err)) {
            fprintf(stderr, "mlwsvm run: %s\n", err.msg);
            VEC_FREE(opts);
            vm_free(vm);
            return 2;
        }
    }
    VEC_FREE(opts);
    if (g_bundle) {
        vm->bundle = g_bundle;
        for (uint32_t i = 0; i + 1 < g_bundle->nopts; i += 2) {
            MlwsError err;
            if (!vm_set_option(vm, g_bundle->opts[i], g_bundle->opts[i + 1], &err)) {
                fprintf(stderr, "%s: %s\n", g_bundle->path, err.msg);
                vm_free(vm);
                return 2;
            }
        }
        vm_options_from_env(vm); /* the environment still has the last word */
    }
    /* `--also b.masm args...` starts another program in the same run (vm_run_files). */
    VEC(ProgSpec) progs = {0};
    ProgSpec first = {file, 0, prog_argv};
    VEC_PUSH(progs, first);
    for (int i = 0; i < prog_argc; i++) {
        if (g_bundle || strcmp(prog_argv[i], "--also")) {
            progs.v[progs.n - 1].argc++;
            continue;
        }
        if (i + 1 >= prog_argc) {
            fprintf(stderr, "mlwsvm run: --also needs a program file\n");
            VEC_FREE(progs);
            vm_free(vm);
            return 2;
        }
        ProgSpec next = {prog_argv[i + 1], 0, prog_argv + i + 2};
        VEC_PUSH(progs, next);
        i++;
    }
    for (int k = 0; k < progs.v[0].argc; k++) VEC_PUSH(vm->prog_args, xstrdup(prog_argv[k]));
    if (gc_stress) vm->gc_stress = true;
    if (gc_verify) vm->gc_verify = true;
    if (unsafe_native) vm->unsafe_native = true;
    if (no_cache) vm->no_cache = true;
    if (trace && !tools_trace(vm, trace, trace_limit)) {
        fprintf(stderr, "mlwsvm run: cannot write trace file %s\n", trace);
        vm_free(vm);
        return 1;
    }
    if (profile) tools_profile(vm);
    if (monitor) {
        char err[256];
        if (!tools_monitor(vm, monitor, err, sizeof err)) {
            fprintf(stderr, "mlwsvm run: %s\n", err);
            vm_free(vm);
            return 1;
        }
        if ((mcert != NULL) != (mkey != NULL)) {
            fprintf(stderr, "mlwsvm run: --monitor-cert and --monitor-key go together\n");
            vm_free(vm);
            return 2;
        }
        if (mcert && !tools_monitor_tls(vm, mcert, mkey, err, sizeof err)) {
            fprintf(stderr, "mlwsvm run: %s\n", err);
            vm_free(vm);
            return 1;
        }
        const char *scheme = tools_monitor_scheme(vm);
        if (actions) tools_monitor_actions(vm);
        if (mtokens && !tools_monitor_tokens(vm, mtokens, err, sizeof err)) {
            fprintf(stderr, "mlwsvm run: --monitor-tokens: %s\n", err);
            vm_free(vm);
            return 1;
        }
        const char *token = tools_monitor_key(vm, getenv("MLWSVM_MONITOR_TOKEN"));
        if (token) {
            fprintf(stderr, "mlwsvm: monitor at %s://%s/#token=%s  (%s with that token)\n", scheme, tools_monitor_addr(vm),
                    token, actions ? "actions allowed" : "an admin's key");
        } else if (mcert) {
            fprintf(stderr, "mlwsvm: monitor at %s://%s/\n", scheme, tools_monitor_addr(vm));
        } else {
            fprintf(stderr, "mlwsvm: monitor at http://%s/  (or: mlwsvm top %s)\n", tools_monitor_addr(vm),
                    tools_monitor_addr(vm));
        }
        vm->hold = hold;
    } else if (actions || mcert || mkey || mtokens) {
        fprintf(stderr, "mlwsvm run: --monitor-actions, --monitor-tokens, --monitor-cert and --monitor-key need --monitor\n");
        vm_free(vm);
        return 2;
    }
    tool_env_libpaths(&g_env, vm); /* (each program's own directory is searched first for its modules) */
    RunResult *rs = xcalloc(progs.n, sizeof *rs);
    vm_run_files(vm, progs.v, (int)progs.n, rs);
    fflush(stdout);
    /* Each program's failure is reported; the exit status is the first
     * program's (in command-line order) that did not succeed, else 0. */
    int rc = 0;
    bool stop = false;
    for (size_t i = 0; i < progs.n && !stop; i++) {
        RunResult *x = &rs[i];
        int prc = 0;
        if (x->status == RUN_LOAD_ERROR) {
            print_error(&x->err);
            prc = 65;
            stop = true; /* nothing ran */
        } else if (x->status == RUN_TRAP) {
            if (progs.n > 1) fprintf(stderr, "%s: ", progs.v[i].path);
            fprintf(stderr, "runtime error[%s]: %s\n%s", x->err.code, x->err.msg, x->backtrace ? x->backtrace : "");
            prc = 70;
        } else {
            prc = (int)(x->exit_code & 0xFF);
        }
        if (!rc) rc = prc;
    }
    RunResult r = rs[0]; /* --stats and --profile describe the first program's main, and every process */
    for (size_t i = 1; i < progs.n; i++) run_result_free(&rs[i]);
    free(rs);
    VEC_FREE(progs);
    if (stats && r.status != RUN_LOAD_ERROR) {
        fprintf(stderr,
                "--- mlwsvm stats ---\n"
                "instructions:     %llu\n"
                "wall time:        %.3f ms\n"
                "speed:            %.1f M insn/s\n"
                "max call depth:   %u\n"
                "stack peak:       %llu bytes\n"
                "raw allocs/frees: %llu / %llu\n"
                "raw peak:         %llu bytes\n"
                "raw leaked:       %llu bytes\n"
                "heap peak:        %llu bytes\n"
                "heap at exit:     %llu bytes\n"
                "objects:          %llu allocated, %llu collected\n"
                "gc:               %llu collections (%llu of the whole heap), %.3f ms\n"
                "heap chunks:      %llu bytes, %.0f%% of their lines in use at the last collection\n"
                "processes:        %llu spawned, %llu at most at once, %llu time slices\n"
                "scheduler:        %llu slices went straight on into the next, %llu timers at most at once\n"
                "all instructions: %llu (every process)\n",
                (unsigned long long)r.insns, (double)r.wall_ns / 1e6,
                r.wall_ns ? (double)r.insns / ((double)r.wall_ns / 1e9) / 1e6 : 0.0, r.max_depth,
                (unsigned long long)r.stack_peak_bytes, (unsigned long long)r.raw_allocs,
                (unsigned long long)r.raw_frees, (unsigned long long)r.raw_peak, (unsigned long long)r.raw_leaked,
                (unsigned long long)r.heap_peak, (unsigned long long)r.heap_live,
                (unsigned long long)r.objects_allocated, (unsigned long long)r.objects_freed,
                (unsigned long long)r.gc_count, (unsigned long long)r.gc_majors, (double)r.gc_ns / 1e6, 
                (unsigned long long)r.chunk_bytes, r.chunk_lines ? 100.0 * (double)r.chunk_lines_used / (double)r.chunk_lines : 0.0, (unsigned long long)r.spawned,
                (unsigned long long)r.max_live, (unsigned long long)r.slices, (unsigned long long)r.straight,
                (unsigned long long)r.timers_most, (unsigned long long)r.total_insns);
    }
    if (profile && r.status != RUN_LOAD_ERROR) tools_profile_report(vm, stderr, flame);
    run_result_free(&r);
    vm_free(vm);
    return rc;
}

/* mlwsvm serve: a VM that stays up, starting programs from a directory when
 * the monitor is asked to (POST /api/programs, or the dashboard). */
static int cmd_serve(int argc, char **argv) {
    const char *monitor = "127.0.0.1:7070", *programs = NULL, *mcert = NULL, *mkey = NULL, *mtokens = NULL;
    VEC(const char *) opts = {0};
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--monitor") && i + 1 < argc) monitor = argv[++i];
        else if (!strcmp(argv[i], "--programs") && i + 1 < argc) programs = argv[++i];
        else if (!strcmp(argv[i], "--monitor-tokens") && i + 1 < argc) mtokens = argv[++i];
        else if (!strcmp(argv[i], "--monitor-cert") && i + 1 < argc) mcert = argv[++i];
        else if (!strcmp(argv[i], "--monitor-key") && i + 1 < argc) mkey = argv[++i];
        else if (!strncmp(argv[i], "--", 2) && vm_option_known(argv[i] + 2) && i + 1 < argc) {
            VEC_PUSH(opts, argv[i] + 2);
            VEC_PUSH(opts, argv[++i]);
        } else {
            fprintf(stderr, "mlwsvm serve: unexpected argument '%s'\n", argv[i]);
            VEC_FREE(opts);
            return 2;
        }
    }
    if (!programs || (mcert != NULL) != (mkey != NULL)) {
        fprintf(stderr, "usage: mlwsvm serve --programs DIR [--monitor [HOST:]PORT] [--monitor-tokens FILE] "
                        "[--monitor-cert FILE --monitor-key FILE] [VM options]\n");
        VEC_FREE(opts);
        return 2;
    }
    VM *vm = vm_new();
    char err[256];
    for (size_t i = 0; i < opts.n; i += 2) {
        MlwsError e;
        if (!vm_set_option(vm, opts.v[i], opts.v[i + 1], &e)) {
            fprintf(stderr, "mlwsvm serve: %s\n", e.msg);
            VEC_FREE(opts);
            vm_free(vm);
            return 2;
        }
    }
    VEC_FREE(opts);
    if (!tools_monitor(vm, monitor, err, sizeof err) || !tools_monitor_serve(vm, programs, err, sizeof err) ||
        (mcert && !tools_monitor_tls(vm, mcert, mkey, err, sizeof err)) ||
        (mtokens && !tools_monitor_tokens(vm, mtokens, err, sizeof err))) {
        fprintf(stderr, "mlwsvm serve: %s\n", err);
        vm_free(vm);
        return 1;
    }
    tools_monitor_actions(vm);
    const char *token = tools_monitor_key(vm, getenv("MLWSVM_MONITOR_TOKEN"));
    fprintf(stderr, "mlwsvm: serving at %s://%s/#token=%s  (programs from %s)\n", tools_monitor_scheme(vm),
            tools_monitor_addr(vm), token, programs);
    tool_env_libpaths(&g_env, vm);
    vm_serve(vm);
    vm_free(vm);
    return 0;
}

static bool stdin_line(void *ctx, char *buf, size_t n) {
    (void)ctx;
    return fgets(buf, (int)n, stdin) != NULL;
}

static void stdout_out(void *ctx, const char *s, size_t n) {
    (void)ctx;
    fwrite(s, 1, n, stdout);
    fflush(stdout);
}

static int cmd_debug(int argc, char **argv) {
    if (argc != 1) {
        usage(stderr);
        return 2;
    }
    VM *vm = vm_new();
    MlwsError err = {{0}, {0}};
    if (!tool_env_options(&g_env, vm, &err)) {
        fprintf(stderr, "mlwsvm debug: %s\n", err.msg);
        vm_free(vm);
        return 2;
    }
    tool_env_libpaths(&g_env, vm);
    LModule *root = vm_load_root(vm, argv[0], &err);
    Function *main_fn = root ? vm_find_main(root, &err) : NULL;
    if (!main_fn) {
        print_error(&err);
        vm_free(vm);
        return 65;
    }
    vm->out = stdout_out;
    bool tty = plat_is_tty();
    DebugIO io = {stdout_out, NULL, stdin_line, NULL, true, !tty};
    int rc = debugger_run(vm, root, main_fn, &io);
    vm_free(vm);
    return rc;
}

static char *default_module_name(const char *path) {
    const char *base = path_basename(path);
    const char *dot = strrchr(base, '.');
    return dot ? xstrndup(base, (size_t)(dot - base)) : xstrdup(base);
}

static int cmd_asm(int argc, char **argv) {
    const char *file = NULL, *out = NULL;
    bool pre = false;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "-E")) pre = true;
        else if (!strcmp(argv[i], "-W")) asm_set_warnings(true);
        else file = argv[i];
    }
    if (!file) {
        usage(stderr);
        return 2;
    }
    VEC(char *) lp = {0};
    VEC_PUSH(lp, path_dirname(file));
    for (size_t i = 0; i < g_env.libpaths.n; i++) VEC_PUSH(lp, xstrdup(g_env.libpaths.v[i]));
    MlwsError err = {{0}, {0}};
    int rc = 0;
    if (pre) {
        StrBuf b = {0};
        if (preprocess_file(file, (const char *const *)lp.v, lp.n, &b, &err)) fwrite(b.s, 1, b.n, stdout);
        else print_error(&err), rc = 65;
        sb_free(&b);
    } else {
        char *name = default_module_name(file);
        Module *m = assemble_file(file, name, (const char *const *)lp.v, lp.n, &err);
        free(name);
        if (!m) {
            print_error(&err);
            rc = 65;
        } else {
            StrBuf o = {0};
            if (!out) {
                sb_putn(&o, file, strlen(file) - (str_ends_with(file, ".masm") ? 5 : 0));
                sb_puts(&o, ".mlwso");
            } else {
                sb_puts(&o, out);
            }
            ByteBuf bb = {0};
            module_write(m, &bb);
            if (!write_file(o.s, bb.b, bb.n)) {
                fprintf(stderr, "mlwsvm asm: cannot write %s\n", o.s);
                rc = 1;
            }
            bb_free(&bb);
            sb_free(&o);
            module_free(m);
        }
    }
    for (size_t i = 0; i < lp.n; i++) free(lp.v[i]);
    VEC_FREE(lp);
    return rc;
}

static int cmd_dis(int argc, char **argv) {
    if (argc != 1) {
        usage(stderr);
        return 2;
    }
    const char *file = argv[0];
    MlwsError err = {{0}, {0}};
    Module *m = NULL;
    if (str_ends_with(file, ".mlwso")) {
        size_t len;
        char *data = read_file(file, &len);
        if (!data) {
            fprintf(stderr, "mlwsvm dis: cannot read %s\n", file);
            return 1;
        }
        m = module_read((const uint8_t *)data, len, &err);
        free(data);
    } else {
        VEC(char *) lp = {0};
        VEC_PUSH(lp, path_dirname(file));
        for (size_t i = 0; i < g_env.libpaths.n; i++) VEC_PUSH(lp, xstrdup(g_env.libpaths.v[i]));
        char *name = default_module_name(file);
        m = assemble_file(file, name, (const char *const *)lp.v, lp.n, &err);
        free(name);
        for (size_t i = 0; i < lp.n; i++) free(lp.v[i]);
        VEC_FREE(lp);
    }
    if (!m) {
        print_error(&err);
        return 65;
    }
    StrBuf b = {0};
    int rc = 0;
    if (disasm_module(&b, m, &err)) fwrite(b.s, 1, b.n, stdout);
    else print_error(&err), rc = 65;
    sb_free(&b);
    module_free(m);
    return rc;
}

/* `mlwsvm names [--port N]`: the name service for nodes, lib/std/names.masm,
 * run as a program. */
static int cmd_names(int argc, char **argv) {
    const char *port = NULL;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = argv[++i];
        else {
            fprintf(stderr, "usage: mlwsvm names [--port N]   (4368 unless given)\n");
            return 2;
        }
    }
    if (!g_exe_lib) {
        fprintf(stderr, "mlwsvm names: lib/ is not beside this executable\n");
        return 1;
    }
    char *std = path_join(g_exe_lib, "std");
    char *file = path_join(std, "names.masm");
    char *args[2] = {file, (char *)port};
    int rc = cmd_run(port ? 2 : 1, args);
    free(file);
    free(std);
    return rc;
}

/* A program bundled into this executable: its command line is all the
 * program's, as if given to `run` after the file. */
static int run_bundle(int argc, char **argv) {
    char **args = xcalloc((size_t)argc + 1, sizeof *args);
    args[0] = g_bundle->root;
    for (int i = 1; i < argc; i++) args[i] = argv[i];
    int rc = cmd_run(argc, args);
    free(args);
    return rc;
}

int main(int argc, char **argv) {
    plat_stdio_init();
    env_init(argv[0]);
    if (g_env.exe) {
        MlwsError err;
        g_bundle = bundle_read(g_env.exe, &err);
        if (!g_bundle && err.code[0]) {
            fprintf(stderr, "error[%s]: %s\n", err.code, err.msg);
            return 65;
        }
        if (g_bundle) return run_bundle(argc, argv);
    }
    if (argc < 2) {
        usage(stderr);
        return 2;
    }
    const char *cmd = argv[1];
    int n = take_lib_opts(argc - 2, argv + 2, !strcmp(cmd, "run"));
    if (strcmp(cmd, "run")) finish_libpaths();
    if (!strcmp(cmd, "debug") || !strcmp(cmd, "dap")) n = take_vm_opts(n, argv + 2, cmd);
    char **args = argv + 2;
    int rc;
    if (n < 0) rc = 2;
    else if (!strcmp(cmd, "run")) rc = cmd_run(n, args);
    else if (!strcmp(cmd, "asm")) rc = cmd_asm(n, args);
    else if (!strcmp(cmd, "dis")) rc = cmd_dis(n, args);
    else if (!strcmp(cmd, "test")) rc = tool_test(n, args, &g_env);
    else if (!strcmp(cmd, "debug")) rc = cmd_debug(n, args);
    else if (!strcmp(cmd, "serve")) rc = cmd_serve(n, args);
    else if (!strcmp(cmd, "top")) rc = tool_top(n, args);
    else if (!strcmp(cmd, "token")) rc = tool_token(n, args);
    else if (!strcmp(cmd, "names")) rc = cmd_names(n, args);
    else if (!strcmp(cmd, "doc")) rc = tool_doc(n, args);
    else if (!strcmp(cmd, "ext")) rc = tool_ext(n, args, &g_env);
    else if (!strcmp(cmd, "lib")) rc = tool_lib(n, args, &g_env);
    else if (!strcmp(cmd, "bundle")) rc = tool_bundle(n, args, &g_env);
    else if (!strcmp(cmd, "dap")) rc = tool_dap(n, args, &g_env);
    else if (!strcmp(cmd, "opt")) rc = tool_opt(n, args, &g_env);
    else if (!strcmp(cmd, "bindgen")) rc = tool_bindgen(n, args);
    else if (!strcmp(cmd, "fuzz")) rc = tool_fuzz(n, args);
    else if (!strcmp(cmd, "version") || !strcmp(cmd, "--version")) {
        printf("mlwsvm %s\n", MLWSVM_VERSION);
        rc = 0;
    } else if (!strcmp(cmd, "help") || !strcmp(cmd, "--help") || !strcmp(cmd, "-h")) {
        usage(stdout);
        rc = 0;
    } else {
        fprintf(stderr, "mlwsvm: unknown command '%s'\n", cmd);
        usage(stderr);
        rc = 2;
    }
    for (size_t i = 0; i < g_env.libpaths.n; i++) free(g_env.libpaths.v[i]);
    VEC_FREE(g_env.libpaths);
    for (size_t i = 0; i < g_env.vmopts.n; i++) free(g_env.vmopts.v[i]);
    VEC_FREE(g_env.vmopts);
    free(g_exe_lib);
    return rc;
}
