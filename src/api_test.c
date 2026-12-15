/* Host API behavior the corpus cannot express: sealed globals, values
   crossing in and out, and calling a script function from C. Exit status is
   the number of failures. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "filo.h"
#include "filo_libc.h"

static int failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                 \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

enum {
    MEM_PERSISTENT = 1U << 20U,
    MEM_RUN = 1U << 20U,
};

static uint8_t persistent_mem[MEM_PERSISTENT];
static uint8_t run_mem[MEM_RUN];
static filo_ctx CTX;

static void start(void) {
    filo_init(&CTX, &filo_libc_host, persistent_mem, sizeof(persistent_mem), run_mem,
              sizeof(run_mem));
}

/* Compiles and runs src, returning FILO_OK or FILO_ERR. */
static int run(const char *src, filo_value *out) {
    filo_prog prog;
    if (filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) != FILO_OK) {
        return FILO_ERR;
    }
    return filo_run(&CTX, &prog, NULL, out);
}

static void test_globals_cross_both_ways(void) {
    start();
    CHECK(filo_set_global(&CTX, "score", filo_num(7)) == FILO_OK);
    filo_value v = {0};
    CHECK(run("(set score (* score 6))", &v) == FILO_OK);
    CHECK(filo_get_global(&CTX, "score", &v));
    CHECK(v.kind == FILO_NUMBER && v.u.num == 42);

    /* a failed run leaves the globals as they were */
    CHECK(run("(do (set score 1) (error \"stop\"))", &v) == FILO_ERR);
    CHECK(filo_get_global(&CTX, "score", &v));
    CHECK(v.u.num == 42);
}

static void test_seal_refuses_new_globals(void) {
    start();
    filo_value v = {0};
    CHECK(filo_set_global(&CTX, "w", filo_num(80)) == FILO_OK);
    filo_seal_globals(&CTX);

    /* what the host created still reads and writes */
    CHECK(run("(set w (- w 1))", &v) == FILO_OK);
    CHECK(v.u.num == 79);

    /* a name the host never created fails at compile time, not at the first
       time the line happens to run, and the message names it */
    filo_prog prog;
    const char *src = "(set wdith 10)";
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "wdith") != NULL);
    CHECK(strstr(filo_error(&CTX), "undefined global") != NULL);

    /* reading an unknown global is refused the same way */
    src = "(+ w hieght)";
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_ERR);

    /* locals are not globals: let bindings and parameters still work, since
       the lowering resolves scope before it ever interns a name */
    CHECK(run("(let ((x 2) (y 3)) (* x y))", &v) == FILO_OK);
    CHECK(v.u.num == 6);
    CHECK(run("((fn (a b) (+ a b)) 1 2)", &v) == FILO_OK);
    CHECK(v.u.num == 3);
}

/* The table holds FILO_SYMBOLS_MAX names, a build setting; one more is an
   error, not a write past the end. */
static void test_symbol_table_is_bounded(void) {
    start();
    char name[16];
    uint32_t made = CTX.nsymbols;
    for (uint32_t i = made; i < FILO_SYMBOLS_MAX; i++) {
        (void)snprintf(name, sizeof(name), "g%u", i);
        CHECK(filo_set_global(&CTX, name, filo_num(i)) == FILO_OK);
    }
    CHECK(filo_set_global(&CTX, "one_too_many", filo_num(0)) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "too many globals") != NULL);
    filo_value v = {0};
    CHECK(run("(def another 1)", &v) == FILO_ERR);
}

static void test_seal_is_off_until_asked(void) {
    start();
    filo_value v = {0};
    CHECK(run("(set fresh 5)", &v) == FILO_OK);
    CHECK(filo_get_global(&CTX, "fresh", &v));
    CHECK(v.u.num == 5);
}

static void test_host_calls_a_script_function(void) {
    start();
    filo_value v = {0};
    CHECK(run("(def double (fn (n) (* n 2)))", &v) == FILO_OK);
    filo_value fn = {0};
    CHECK(filo_get_global(&CTX, "double", &fn));
    CHECK(fn.kind == FILO_FUNC);

    /* the function survives its run: the value went to the persistent arena
       with the frame it captured */
    filo_prog prog;
    const char *src = "(double 21)";
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_OK);
    CHECK(filo_run(&CTX, &prog, NULL, &v) == FILO_OK);
    CHECK(v.u.num == 42);

    filo_value arg = filo_num(4);
    CHECK(filo_call(&CTX, &fn, &arg, 1, &v) == FILO_OK);
    CHECK(v.u.num == 8);
}

/* A host loop keeps one result at a time: a thousand results, each a list
   with a string in it, in an arena that holds a few dozen of them. */
static void test_keep_holds_one_result(void) {
    static uint8_t small_run[32 * 1024];
    static uint8_t small_lasting[32 * 1024];
    filo_host host = filo_libc_host;
    filo_init(&CTX, &host, small_lasting, sizeof(small_lasting), small_run, sizeof(small_run));
    CHECK(filo_strings_register(&CTX, &filo_libc_strings) == FILO_OK);
    filo_value v = {0};
    filo_prog prog;
    const char *src = "(def step (fn (st) (list (+ (nth st 0) 1) (str-concat \"line number \" "
                      "(string (nth st 0))))))";
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_OK);
    CHECK(filo_run(&CTX, &prog, NULL, &v) == FILO_OK);
    filo_value fn = {0};
    CHECK(filo_get_global(&CTX, "step", &fn));
    filo_value items[2] = {filo_num(0), filo_cstring("")};
    filo_value state = {0};
    CHECK(filo_list(&CTX, items, 2, &state) == FILO_OK);
    size_t mark = CTX.run.used;
    size_t most = 0;
    for (int i = 0; i < 1000; i++) {
        filo_value next = {0};
        CHECK(filo_call(&CTX, &fn, &state, 1, &next) == FILO_OK);
        filo_keep(&CTX, mark, &next);
        state = next;
        most = CTX.run.used > most ? CTX.run.used : most;
    }
    CHECK(state.kind == FILO_LIST && state.u.seq.items[0].u.num == 1000);
    CHECK(state.u.seq.items[1].kind == FILO_STRING && state.u.seq.items[1].u.str.len == 15);
    CHECK(memcmp(state.u.seq.items[1].u.str.ptr, "line number 999", 15) == 0);
    CHECK(most - mark < 1024); /* one result's worth, not a thousand */
    start();
}

static int host_calls = 0;

static int b_set_key(filo_ctx *ctx, const filo_value *args, uint32_t n, filo_value *out) {
    (void)ctx;
    (void)args;
    (void)n;
    host_calls++;
    *out = filo_num(0);
    return FILO_OK;
}

/* A host that registers builtins must not have to tell "the script asked to
   stop" apart from "the script broke": exit is not an error, wherever it is
   raised, and the builtin whose argument raised it is never called. */
static void test_exit_reaches_the_host_as_a_value(void) {
    start();
    CHECK(filo_register_builtin(&CTX, "set-key", b_set_key) == FILO_OK);
    filo_value v = {0};

    host_calls = 0;
    CHECK(run("(let () (set-key \"q\" (exit 5)))", &v) == FILO_OK);
    CHECK(v.kind == FILO_NUMBER && v.u.num == 5);
    CHECK(host_calls == 0);

    host_calls = 0;
    CHECK(run("(set-key \"q\" 1)", &v) == FILO_OK);
    CHECK(host_calls == 1);

    /* and from inside a closure a builtin of the core runs for us */
    CHECK(run("(map (fn (x) (exit 9)) (list 1 2))", &v) == FILO_OK);
    CHECK(v.u.num == 9);
}

/* A host that has no libm supplies no table, and then the builtins it cannot
   back are not registered at all: a script naming one fails to compile, which
   is earlier and clearer than failing at the call. */
static void test_math_registers_only_what_the_host_backs(void) {
    start();
    CHECK(filo_math_register(&CTX, NULL) == FILO_OK);
    filo_value v = {0};
    CHECK(run("(floor 2.7)", &v) == FILO_OK);
    CHECK(v.u.num == 2);
    CHECK(run("(math-max 1 5 3)", &v) == FILO_OK);
    CHECK(v.u.num == 5);

    filo_prog prog;
    const char *src = "(sqrt 16)";
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_OK);
    CHECK(filo_run(&CTX, &prog, NULL, &v) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "sqrt") != NULL);

    /* with a table, the same name works */
    start();
    CHECK(filo_math_register(&CTX, &filo_libc_math) == FILO_OK);
    CHECK(run("(sqrt 16)", &v) == FILO_OK);
    CHECK(v.u.num == 4);
}

static void test_limits_are_enforced(void) {
    start();
    filo_prog prog;
    const char *src = "(let () (def loop (fn (n) (loop (+ n 1)))) (loop 0))";
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_OK);
    filo_limits tight = {500, 16};
    filo_value v = {0};
    CHECK(filo_run(&CTX, &prog, &tight, &v) == FILO_ERR);
    CHECK(filo_error(&CTX)[0] != '\0');
}

/* ---- bytecode ---- */

static uint8_t unit_buf[1U << 16U];

/* Builds a unit from sources compiled in CTX: entries named after the
   sources' order, "e0", "e1", … */
static size_t build(const char *const *srcs, uint32_t n) {
    static filo_prog progs[4];
    static const char *names[4] = {"e0", "e1", "e2", "e3"};
    filo_bc_entry entries[4];
    for (uint32_t i = 0; i < n; i++) {
        CHECK(filo_compile(&CTX, (const uint8_t *)srcs[i], strlen(srcs[i]), &progs[i]) == FILO_OK);
        entries[i].name = names[i];
        entries[i].prog = &progs[i];
    }
    size_t len = 0;
    CHECK(filo_bc_build(&CTX, entries, n, unit_buf, sizeof(unit_buf), &len) == FILO_OK);
    return len;
}

static void test_bc_short_buffer_says_the_size(void) {
    start();
    filo_prog prog;
    const char *src = "(+ 1 2)";
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_OK);
    filo_bc_entry e = {"main", &prog};
    size_t len = 0;
    CHECK(filo_bc_build(&CTX, &e, 1, unit_buf, 8, &len) == FILO_ERR);
    CHECK(len > 8);
    size_t need = len;
    CHECK(filo_bc_build(&CTX, &e, 1, unit_buf, need, &len) == FILO_OK);
    CHECK(len == need);
}

static void test_bc_refuses_a_damaged_unit(void) {
    start();
    const char *src[] = {"(+ 1 2)"};
    size_t len = build(src, 1);
    const filo_unit *u = NULL;
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    unit_buf[len - 1] ^= 1U; /* one bit anywhere */
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "checksum") != NULL);
    unit_buf[len - 1] ^= 1U;
    unit_buf[0] = 'X';
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "not a Filo unit") != NULL);
    unit_buf[0] = 0x7F;
    CHECK(filo_bc_load(&CTX, unit_buf, len - 1, &u) == FILO_ERR);
}

static int twice(filo_ctx *ctx, const filo_value *args, uint32_t n, filo_value *out) {
    double x = 0;
    if (n != 1 || filo_arg_num(ctx, &args[0], &x) != FILO_OK) {
        return filo_fail(ctx, "twice expects a number");
    }
    *out = filo_num(x * 2);
    return FILO_OK;
}

static int b_grant(filo_ctx *ctx, const filo_value *args, uint32_t n, filo_value *out) {
    (void)args;
    (void)n;
    filo_grant_steps(ctx, 400);
    *out = filo_num(0);
    return FILO_OK;
}

/* A loop past its step limit fails; the same loop with steps granted as it
   goes runs to the end, as source and as bytecode. */
static void test_grant_steps(void) {
    static const char *const src[] = {
        "(def spin (fn (n g) (if (= n 0) 0 (do (if g (grant) 0) (spin (- n 1) g)))))"
        "(spin 60 #f)",
        "(def spin (fn (n g) (if (= n 0) 0 (do (if g (grant) 0) (spin (- n 1) g)))))"
        "(spin 60 #t)",
    };
    filo_limits limits = {300U, 0U};
    for (int i = 0; i < 2; i++) {
        start();
        CHECK(filo_register_builtin(&CTX, "grant", b_grant) == FILO_OK);
        filo_prog prog;
        filo_value v = {0};
        CHECK(filo_compile(&CTX, (const uint8_t *)src[i], strlen(src[i]), &prog) == FILO_OK);
        CHECK(filo_run(&CTX, &prog, &limits, &v) == (i == 0 ? FILO_ERR : FILO_OK));
        size_t len = build(&src[i], 1);
        const filo_unit *u = NULL;
        CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
        CHECK(filo_bc_run(&CTX, u, "e0", &limits, &v) == (i == 0 ? FILO_ERR : FILO_OK));
    }
    start();
    CTX.limits.step_limit = 0; /* no limit: nothing to raise */
    filo_grant_steps(&CTX, 10);
    CHECK(CTX.limits.step_limit == 0);
}

/* The imports are the capability list: a context without one of them does
   not load the unit at all, rather than failing at the call. */
static void test_bc_missing_builtin_fails_the_load(void) {
    start();
    CHECK(filo_register_builtin(&CTX, "twice", twice) == FILO_OK);
    const char *src[] = {"(twice 21)"};
    size_t len = build(src, 1);
    const filo_unit *u = NULL;
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    filo_value v;
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_OK);
    CHECK(v.kind == FILO_NUMBER && v.u.num == 42);
    CHECK(filo_bc_has(u, "e0"));
    CHECK(!filo_bc_has(u, "nope"));
    CHECK(filo_bc_run(&CTX, u, "nope", NULL, &v) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "no entry point") != NULL);
    start(); /* a context that never registered twice */
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_ERR);
    CHECK(strcmp(filo_error(&CTX), "missing (1): twice") == 0);
}

static int thrice(filo_ctx *ctx, const filo_value *a, uint32_t n, filo_value *out) {
    (void)ctx;
    (void)n;
    *out = filo_num(a[0].u.num * 3);
    return FILO_OK;
}

/* Everything a unit needs and the context lacks is refused together: the
   functions it calls and the globals it only reads. */
static void test_bc_load_names_all_that_is_missing(void) {
    start();
    CHECK(filo_register_builtin(&CTX, "twice", twice) == FILO_OK);
    CHECK(filo_register_builtin(&CTX, "thrice", thrice) == FILO_OK);
    const char *src[] = {"(+ (twice W) (thrice 1))"};
    size_t len = build(src, 1);
    const filo_unit *u = NULL;
    start();
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_ERR);
    CHECK(strcmp(filo_error(&CTX), "missing (3): twice thrice W") == 0);
}

/* A global the unit reads and never writes is the host's to provide: the
   load refuses without it; the lazy load leaves it to fail when read, as
   the interpreter does. One the unit writes is its own. */
static void test_bc_globals_read_only_are_externs(void) {
    start();
    const char *src[] = {"(+ W 1)"};
    size_t len = build(src, 1);
    const filo_unit *u = NULL;
    filo_value v;
    start();
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_ERR);
    CHECK(strcmp(filo_error(&CTX), "missing (1): W") == 0);
    CHECK(filo_bc_load_lazy(&CTX, unit_buf, len, &u) == FILO_OK);
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "undefined global: W") != NULL);
    start();
    CHECK(filo_set_global(&CTX, "W", filo_num(41)) == FILO_OK);
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_OK && v.u.num == 42);

    start();
    const char *own[] = {"(def n 5)", "(+ n 1)"};
    len = build(own, 2);
    start();
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
}

/* Where a function comes from is the VM's business: compiled against a
   builtin, the unit runs where the name is a function in Filo, and the
   other way round, the function a value there too. */
static void test_bc_functions_resolve_whatever_their_origin(void) {
    start();
    CHECK(filo_register_builtin(&CTX, "twice", twice) == FILO_OK);
    const char *calls[] = {"(twice 21)"};
    size_t len = build(calls, 1);
    const filo_unit *u = NULL;
    filo_value v;
    start();
    CHECK(run("(def twice (fn (x) (* x 2)))", &v) == FILO_OK);
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_OK && v.u.num == 42);

    start();
    CHECK(run("(def twice (fn (x) (* x 2)))", &v) == FILO_OK);
    const char *uses[] = {"(twice 21)", "(fold (fn (a b) (+ a b)) 0 (map twice (list 1 2)))"};
    len = build(uses, 2);
    start();
    CHECK(filo_register_builtin(&CTX, "twice", twice) == FILO_OK);
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_OK && v.u.num == 42);
    CHECK(filo_bc_run(&CTX, u, "e1", NULL, &v) == FILO_OK && v.u.num == 6);
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_OK && v.u.num == 42);
}

/* What a unit declares is read without loading it: a context lacking what
   it imports can still tell a command from an app. */
static void test_bc_declares_without_loading(void) {
    start();
    CHECK(filo_register_builtin(&CTX, "twice", twice) == FILO_OK);
    const char *src[] = {"(twice 1)", "2"};
    size_t len = build(src, 2);
    start(); /* no twice here: the load would refuse */
    CHECK(filo_bc_declares(unit_buf, len, "e0"));
    CHECK(filo_bc_declares(unit_buf, len, "e1"));
    CHECK(!filo_bc_declares(unit_buf, len, "main"));
    uint32_t count = 0;
    filo_str name = {NULL, 0};
    CHECK(filo_bc_entry_at(unit_buf, len, 1, &count, &name) && count == 2 && name.len == 2 &&
          memcmp(name.ptr, "e1", 2) == 0);
    CHECK(!filo_bc_entry_at(unit_buf, len, 2, &count, &name));
    unit_buf[len - 1] ^= 1U; /* damaged: nothing is declared */
    CHECK(!filo_bc_declares(unit_buf, len, "e0"));
    CHECK(!filo_bc_entry_at(unit_buf, len, 0, &count, &name));
}

/* A builtin named outside a call is a function value, the same one every
   time — through the tree, through the bytecode, and bound to an extern. */
static void test_builtins_are_values(void) {
    start();
    filo_value v;
    CHECK(run("(= + +)", &v) == FILO_OK && v.kind == FILO_BOOL && v.u.b);
    CHECK(run("(fold + 0 (list 1 2 3))", &v) == FILO_OK && v.u.num == 6);
    CHECK(run("(type-of +)", &v) == FILO_OK && v.kind == FILO_STRING && v.u.str.len == 4 &&
          memcmp(v.u.str.ptr, "func", 4) == 0);
    const char *srcs[] = {"(map - (list 1 2))", "(= + +)", "(nth (map list (list 7 8)) 1)"};
    size_t len = build(srcs, 3);
    const filo_unit *u = NULL;
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_OK && v.kind == FILO_LIST &&
          v.u.seq.len == 2 && v.u.seq.items[1].u.num == -2);
    CHECK(filo_bc_run(&CTX, u, "e1", NULL, &v) == FILO_OK && v.u.b);
    CHECK(filo_bc_run(&CTX, u, "e2", NULL, &v) == FILO_OK && v.kind == FILO_LIST &&
          v.u.seq.len == 1 && v.u.seq.items[0].u.num == 8);
    /* a global holding the builtin is the same value as the builtin */
    CHECK(run("(def add +)", &v) == FILO_OK);
    CHECK(run("(= add +)", &v) == FILO_OK && v.u.b);
}

/* A full arena says which one and how big it is: what a board refusing a
   program would need to tell. */
static void test_out_of_memory_names_the_arena(void) {
    static uint8_t small_run[4096];
    filo_init(&CTX, &filo_libc_host, persistent_mem, sizeof(persistent_mem), small_run,
              sizeof(small_run));
    filo_value v;
    CHECK(run("(map (fn (i) (list i i i i)) (range 10000))", &v) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "out of memory: the run arena (4 KB) is full") != NULL);
}

/* A run whose globals do not fit the persistent arena fails whole: none
   of them is left pointing into the run arena, which the next run reuses. */
static void test_globals_that_do_not_fit_leave_no_trace(void) {
    static uint8_t small_persistent[6000];
    filo_init(&CTX, &filo_libc_host, small_persistent, sizeof(small_persistent), run_mem,
              sizeof(run_mem));
    filo_value v = {0};
    CHECK(run("(def a 0) (def b 0)", &v) == FILO_OK);
    CHECK(run("(def b (list 1 2 3)) (def a (map (fn (i) (* i 2)) (range 2000))) (def c 1)", &v) ==
          FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "the persistent arena") != NULL);
    CHECK(run("(map (fn (i) (list i i)) (range 300))", &v) == FILO_OK); /* the run arena, reused */
    CHECK(run("(list a b)", &v) == FILO_OK);
    CHECK(v.kind == FILO_LIST && v.u.seq.len == 2 && v.u.seq.items[0].kind == FILO_NUMBER &&
          v.u.seq.items[1].kind == FILO_NUMBER && v.u.seq.items[1].u.num == 0);
    CHECK(run("c", &v) == FILO_ERR);
    CHECK(run("(def d (list 4 5))", &v) == FILO_OK); /* and the room it took is back */
}

/* Globals written run after run do not fill the persistent arena: the
   values left behind are packed before a later run. A 48 KB arena, a list
   of 50 reversed and a string made 20000 times, with a closure and two
   globals sharing a list looking on; without packing the arena is full by
   the fortieth run. */
static void test_rewritten_globals_do_not_fill_the_arena(void) {
    static uint8_t small_persistent[48 * 1024];
    filo_init(&CTX, &filo_libc_host, small_persistent, sizeof(small_persistent), run_mem,
              sizeof(run_mem));
    filo_value v = {0};
    CHECK(run("(def g (range 50)) (def s \"\") (def f (let ((n 5)) (fn (x) (+ x n)))) "
              "(def a (range 20)) (def b a)",
              &v) == FILO_OK);
    filo_prog prog;
    const char *src = "(do (set g (reverse g)) (set s (string (+ 1000 (nth g 0)))))";
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_OK);
    int runs = 0;
    while (runs < 20000 && filo_run(&CTX, &prog, NULL, NULL) == FILO_OK) {
        runs++;
    }
    CHECK(runs == 20000);
    if (runs < 20000) {
        printf("  run %d: %s\n", runs, filo_error(&CTX));
    }
    CHECK(CTX.persistent.top < sizeof(small_persistent) / 2);
    CHECK(run("(list (nth g 0) s (f 1) (nth a 3) (nth b 3) (length b))", &v) == FILO_OK);
    CHECK(v.kind == FILO_LIST && v.u.seq.len == 6);
    if (v.kind == FILO_LIST && v.u.seq.len == 6) {
        const filo_value *i = v.u.seq.items;
        CHECK(i[0].kind == FILO_NUMBER && i[0].u.num == 0); /* reversed an even number of times */
        CHECK(i[1].kind == FILO_STRING && i[1].u.str.len == 4 &&
              memcmp(i[1].u.str.ptr, "1000", 4) == 0);
        CHECK(i[2].kind == FILO_NUMBER && i[2].u.num == 6);
        CHECK(i[3].u.num == 3 && i[4].u.num == 3 && i[5].u.num == 20);
    }
}

/* A bundle's members by position: a listing, or the only member of a
   bundle renamed on its way somewhere. */
static void test_bundle_members_by_position(void) {
    start();
    const char *one[] = {"1"};
    size_t len = build(one, 1);
    static uint8_t first[4096];
    memcpy(first, unit_buf, len);
    const char *two[] = {"2"};
    size_t len2 = build(two, 1);
    filo_bundle_member m[2] = {{"alpha", first, len}, {"beta", unit_buf, len2}};
    static uint8_t bundle[16384];
    size_t blen = 0;
    CHECK(filo_bundle_build(&CTX, m, 2, bundle, sizeof(bundle), &blen) == FILO_OK);
    uint32_t count = 0;
    filo_str name = {NULL, 0};
    const uint8_t *unit = NULL;
    size_t ulen = 0;
    CHECK(filo_bundle_at(&CTX, bundle, blen, 1, &count, &name, &unit, &ulen) == FILO_OK);
    CHECK(count == 2 && name.len == 4 && memcmp(name.ptr, "beta", 4) == 0 && ulen == len2);
    CHECK(filo_bundle_at(&CTX, bundle, blen, 2, &count, &name, &unit, &ulen) == FILO_ERR);
    CHECK(count == 2);
}

/* Entry points of one unit share its globals, as a screen's hooks share
   what its init defined. */
static void test_bc_entries_share_globals(void) {
    start();
    const char *src[] = {"(def n 5)", "(set n (+ n 1))"};
    size_t len = build(src, 2);
    const filo_unit *u = NULL;
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    filo_value v;
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_OK);
    CHECK(filo_bc_run(&CTX, u, "e1", NULL, &v) == FILO_OK);
    CHECK(filo_bc_run(&CTX, u, "e1", NULL, &v) == FILO_OK);
    CHECK(filo_get_global(&CTX, "n", &v) && v.u.num == 7);
}

/* A function kept past the run takes of the frames it captured only what
   it can read: bytecode holds every top-level let in one frame, and a list
   no function sees must not fill the persistent arena. */
static void test_bc_persists_what_closures_read(void) {
    start();
    const char *src[] = {
        "(let ((big (map (fn (x) x) (range 0 5000)))) (length big))"
        "(let ((n 0) (k 10) (g (fn () 1)))"
        "  (def inc (fn () (set n (+ n 1)) n))"
        "  (def mk (fn (x) (fn () (+ x k))))"
        "  (def h (fn () (g))))"
        "(def outer (fn (p) (let ((q 5)) (def inner (fn () (+ p q))))))",
        "(do (inc) (inc))",
        "(+ ((mk 1)) (do (outer 3) (inner)) (h))",
        "(let ((big (map (fn (x) x) (range 0 5000)))) (def sees (fn () (length big))))",
    };
    size_t len = build(src, 4);
    const filo_unit *u = NULL;
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    filo_value v;
    size_t before = CTX.persistent.top;
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_OK);
    CHECK(CTX.persistent.top - before < 4096); /* the list takes 120 KB */
    CHECK(filo_bc_run(&CTX, u, "e1", NULL, &v) == FILO_OK);
    CHECK(v.kind == FILO_NUMBER && v.u.num == 2);
    CHECK(filo_bc_run(&CTX, u, "e2", NULL, &v) == FILO_OK);
    CHECK(v.kind == FILO_NUMBER && v.u.num == 20);
    CHECK(run("(inc)", &v) == FILO_OK && v.u.num == 3);
    before = CTX.persistent.top;
    CHECK(filo_bc_run(&CTX, u, "e3", NULL, &v) == FILO_OK);
    CHECK(CTX.persistent.top - before > 5000 * sizeof(filo_value)); /* sees reads it */
    CHECK(run("(sees)", &v) == FILO_OK && v.u.num == 5000);
}

/* The IR and the bytecode call each other both ways, and the host calls a
   bytecode function like any other: a closure is a closure. */
static void test_bc_and_ir_call_each_other(void) {
    start();
    filo_value v;
    CHECK(run("(def inc (fn (x) (+ x 1)))", &v) == FILO_OK);
    const char *src[] = {"(do (def dbl (fn (x) (* x 2))) (inc 41))"};
    size_t len = build(src, 1);
    const filo_unit *u = NULL;
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_OK);
    CHECK(v.kind == FILO_NUMBER && v.u.num == 42); /* bytecode called the IR's inc */
    CHECK(run("(fold (fn (acc x) (+ acc x)) 0 (map dbl (list 1 2 3)))", &v) == FILO_OK);
    CHECK(v.kind == FILO_NUMBER && v.u.num == 12); /* map called the bytecode's dbl */
    filo_value fn;
    CHECK(filo_get_global(&CTX, "dbl", &fn));
    filo_value arg = filo_num(5);
    CHECK(filo_call(&CTX, &fn, &arg, 1, &v) == FILO_OK);
    CHECK(v.kind == FILO_NUMBER && v.u.num == 10);
}

/* A sealed context names its globals once; a unit that needs another one
   is refused when it loads. */
static void test_bc_sealed_context_refuses_unknown_globals(void) {
    start();
    CHECK(filo_set_global(&CTX, "known", filo_num(1)) == FILO_OK);
    const char *src[] = {"(+ known other)"};
    size_t len = build(src, 1);
    start();
    CHECK(filo_set_global(&CTX, "known", filo_num(1)) == FILO_OK);
    filo_seal_globals(&CTX);
    const filo_unit *u = NULL;
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "other") != NULL);
}

/* A bundle carries units whole: each member loads and runs as the unit it
   was, the bundle is checked whole, and a name it does not have says so. */
static uint8_t bundle_buf[1U << 16U];
static uint8_t second_unit[1U << 16U];

static void test_bundle_carries_units_whole(void) {
    start();
    const char *one[] = {"(* 6 7)"};
    size_t len_one = build(one, 1);
    memcpy(second_unit, unit_buf, len_one);
    const char *two[] = {"(string (+ 40 2))"};
    size_t len_two = build(two, 1);
    filo_bundle_member m[2] = {{"answer", second_unit, len_one}, {"text", unit_buf, len_two}};
    size_t len = 0;
    CHECK(filo_bundle_build(&CTX, m, 2, bundle_buf, 16, &len) == FILO_ERR); /* says the size */
    size_t need = len;
    CHECK(filo_bundle_build(&CTX, m, 2, bundle_buf, sizeof(bundle_buf), &len) == FILO_OK);
    CHECK(len == need);

    const uint8_t *u = NULL;
    size_t ulen = 0;
    CHECK(filo_bundle_find(&CTX, bundle_buf, len, "answer", &u, &ulen) == FILO_OK);
    CHECK(ulen == len_one && memcmp(u, second_unit, ulen) == 0); /* copied in unchanged */
    CHECK((size_t)(u - bundle_buf) % 8 == 0);
    const filo_unit *unit = NULL;
    filo_value v;
    CHECK(filo_bc_load(&CTX, u, ulen, &unit) == FILO_OK);
    CHECK(filo_bc_run(&CTX, unit, "e0", NULL, &v) == FILO_OK);
    CHECK(v.kind == FILO_NUMBER && v.u.num == 42);
    CHECK(filo_bundle_find(&CTX, bundle_buf, len, "text", &u, &ulen) == FILO_OK);
    CHECK(filo_bc_load(&CTX, u, ulen, &unit) == FILO_OK);
    CHECK(filo_bc_run(&CTX, unit, "e0", NULL, &v) == FILO_OK);
    CHECK(v.kind == FILO_STRING && v.u.str.len == 2 && memcmp(v.u.str.ptr, "42", 2) == 0);

    CHECK(filo_bundle_find(&CTX, bundle_buf, len, "nope", &u, &ulen) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "no bundle member named nope") != NULL);
    bundle_buf[len - 1] ^= 1U; /* a bit anywhere: the whole bundle is refused */
    CHECK(filo_bundle_find(&CTX, bundle_buf, len, "answer", &u, &ulen) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "checksum") != NULL);
    bundle_buf[len - 1] ^= 1U;
    CHECK(filo_bundle_find(&CTX, second_unit, len_one, "answer", &u, &ulen) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "not a Filo bundle") != NULL);

    filo_bundle_member same[2] = {{"x", second_unit, len_one}, {"x", unit_buf, len_two}};
    CHECK(filo_bundle_build(&CTX, same, 2, bundle_buf, sizeof(bundle_buf), &len) == FILO_ERR);
    filo_bundle_member bad[1] = {{"src", (const uint8_t *)"(+ 1 2) is not a unit", 21}};
    CHECK(filo_bundle_build(&CTX, bad, 1, bundle_buf, sizeof(bundle_buf), &len) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "not a unit") != NULL);
}

/* An error says where it happened, apart from its message: the IR from
   the node that failed, a unit from its debug section — the same place —
   and a stripped unit not at all. */
static uint8_t stripped[1U << 16U];

static void test_errors_say_where(void) {
    start();
    uint32_t line = 0;
    uint32_t col = 0;
    filo_prog prog;
    const char *bad = "(def x 1)\n  (list 1\n  2"; /* a list that never closes: where it opens */
    CHECK(filo_compile(&CTX, (const uint8_t *)bad, strlen(bad), &prog) == FILO_ERR);
    CHECK(filo_error_at(&CTX, &line, &col) && line == 2 && col == 3);
    CHECK(strstr(filo_error(&CTX), "line 2, col 3") != NULL);

    const char *src = "(let ((x 1))\n  (+ x \"a\"))";
    filo_value v;
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_OK);
    CHECK(filo_run(&CTX, &prog, NULL, &v) == FILO_ERR);
    CHECK(filo_error_at(&CTX, &line, &col) && line == 2 && col == 3);
    CHECK(strstr(filo_error(&CTX), "line") == NULL); /* the message reads as Go's */

    const char *srcs[] = {src};
    size_t len = build(srcs, 1);
    const filo_unit *u = NULL;
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_ERR);
    line = 0;
    col = 0;
    CHECK(filo_error_at(&CTX, &line, &col) && line == 2 && col == 3);

    size_t slen = 0;
    CHECK(filo_bc_strip(&CTX, unit_buf, len, stripped, sizeof(stripped), &slen) == FILO_OK);
    CHECK(slen < len);
    CHECK(filo_bc_load(&CTX, stripped, slen, &u) == FILO_OK);
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_ERR);
    CHECK(!filo_error_at(&CTX, &line, &col));
    size_t again = 0;
    CHECK(filo_bc_strip(&CTX, stripped, slen, unit_buf, sizeof(unit_buf), &again) == FILO_OK);
    CHECK(again == slen && memcmp(unit_buf, stripped, slen) == 0); /* nothing left to strip */

    const char *ok = "(+ 1 2)";
    CHECK(filo_compile(&CTX, (const uint8_t *)ok, strlen(ok), &prog) == FILO_OK);
    CHECK(filo_run(&CTX, &prog, NULL, &v) == FILO_OK);
    CHECK(!filo_error_at(&CTX, &line, &col)); /* a run that worked leaves no place behind */

    CHECK(filo_set_global(&CTX, "w", filo_num(1)) == FILO_OK);
    filo_seal_globals(&CTX);
    const char *typo = "(+ w\n   wdith)";
    CHECK(filo_compile(&CTX, (const uint8_t *)typo, strlen(typo), &prog) == FILO_ERR);
    CHECK(filo_error_at(&CTX, &line, &col) && line == 2 && col == 4);
}

/* Constants fold before lowering, as the Go engine folds them: a branch an
   if can never take is gone before a sealed table could refuse its names,
   and a call that fails is left to fail when it runs. */
static void test_constants_fold_as_on_go(void) {
    start();
    CHECK(filo_set_global(&CTX, "w", filo_num(1)) == FILO_OK);
    filo_seal_globals(&CTX);
    filo_value v = {0};
    CHECK(run("(if #t (+ w 1) wdith)", &v) == FILO_OK);
    CHECK(v.kind == FILO_NUMBER && v.u.num == 2);
    CHECK(run("(if (< 1 2) 10 wdith)", &v) == FILO_OK); /* (< 1 2) folds to #t first */
    CHECK(v.u.num == 10);
    CHECK(run("(if #f wdith)", &v) == FILO_OK); /* the empty list, as unfolded */
    CHECK(v.kind == FILO_LIST && v.u.seq.len == 0);
    filo_prog prog;
    const char *src = "(+ 1 \"a\")";
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_OK);
    CHECK(filo_run(&CTX, &prog, NULL, &v) == FILO_ERR);
    filo_limits one = {1, 0};
    src = "(* (+ 1 2) (- 10 4))"; /* one node once folded: one step */
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_OK);
    CHECK(filo_run(&CTX, &prog, &one, &v) == FILO_OK && v.u.num == 18);
}

/* A run can stop between any two of its instructions and go on later: the
   same value, the same steps; a builtin calling back runs to its end first;
   anything else started on the context cancels the paused run. */
static void test_runs_pause_and_resume(void) {
    start();
    const char *sum[] = {"(def sum (fn (n) (if (= n 0) 0 (+ n (sum (- n 1)))))) (sum 50)"};
    size_t len = build(sum, 1);
    const filo_unit *u = NULL;
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    filo_value v = {0};
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_OK && v.u.num == 1275);
    uint32_t steps = CTX.steps;
    int pauses = 0;
    int rc = filo_bc_start(&CTX, u, "e0", NULL, 1, &v);
    while (rc == FILO_PAUSED) {
        pauses++;
        rc = filo_bc_resume(&CTX, 1, &v);
    }
    CHECK(rc == FILO_OK && v.kind == FILO_NUMBER && v.u.num == 1275);
    CHECK(CTX.steps == steps);
    CHECK((uint32_t)pauses + 1U == steps); /* every instruction boundary of its own */

    /* map calls the function back on the C stack: no pause inside it */
    const char *mapped[] = {"(length (map (fn (x) (* x x)) (range 100)))"};
    len = build(mapped, 1);
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    CHECK(filo_bc_run(&CTX, u, "e0", NULL, &v) == FILO_OK);
    steps = CTX.steps;
    pauses = 0;
    rc = filo_bc_start(&CTX, u, "e0", NULL, 1, &v);
    while (rc == FILO_PAUSED) {
        pauses++;
        rc = filo_bc_resume(&CTX, 1, &v);
    }
    CHECK(rc == FILO_OK && v.u.num == 100 && CTX.steps == steps);
    CHECK((uint32_t)pauses < steps / 10U);

    /* the step limit counts across resumes */
    filo_limits few = {100, 0};
    len = build(sum, 1);
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    rc = filo_bc_start(&CTX, u, "e0", &few, 10, &v);
    while (rc == FILO_PAUSED) {
        rc = filo_bc_resume(&CTX, 10, &v);
    }
    CHECK(rc == FILO_ERR && strstr(filo_error(&CTX), "step limit") != NULL);

    /* anything else started cancels it, and its globals go back */
    const char *setg[] = {"(def g 1) (sum 20)"};
    len = build(setg, 1);
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    CHECK(filo_bc_start(&CTX, u, "e0", NULL, 5, &v) == FILO_PAUSED);
    CHECK(run("(+ 1 1)", &v) == FILO_OK);
    CHECK(!filo_get_global(&CTX, "g", &v));
    CHECK(filo_bc_resume(&CTX, 5, &v) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "no run is paused") != NULL);
}

/* A debugger's view of a run: held before its first instruction, then its
   calls at every instruction, innermost first, numbered as a listing
   numbers the unit's functions. */
static void test_paused_runs_show_their_calls(void) {
    start();
    const char *sq[] = {"(def sq (fn (x) (* x x))) (+ 1 (sq 7))"};
    size_t len = build(sq, 1);
    const filo_unit *u = NULL;
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    filo_bc_frame fr[4];
    CHECK(filo_bc_frames(&CTX, fr, 4) == 0);
    CHECK(filo_bc_begin(&CTX, u, "e0", NULL) == FILO_PAUSED);
    CHECK(CTX.steps == 0);
    CHECK(filo_bc_frames(&CTX, fr, 4) == 1);
    uint32_t entry = fr[0].fn;
    CHECK(fr[0].noperands == 0);
    uint32_t deepest = 0;
    bool saw_seven = false;
    filo_value v = {0};
    int rc = FILO_PAUSED;
    while (rc == FILO_PAUSED) {
        uint32_t n = filo_bc_frames(&CTX, fr, 4);
        CHECK(n >= 1 && n <= 2 && fr[n - 1].fn == entry);
        deepest = n > deepest ? n : deepest;
        if (n == 2) {
            CHECK(fr[0].fn != entry && fr[0].nslots == 1);
            if (fr[0].slots[0].u.num == 7) {
                saw_seven = true;
            }
            CHECK(filo_bc_frames(&CTX, fr, 1) == 2); /* the count, past cap */
        }
        rc = filo_bc_resume(&CTX, 1, &v);
    }
    CHECK(rc == FILO_OK && v.u.num == 50);
    CHECK(deepest == 2 && saw_seven);
    CHECK(filo_bc_frames(&CTX, fr, 4) == 0);
}

/* testdata/pow.txt pins pow with an integral exponent to the double nearest
   the exact power, bit for bit, on every machine: the Go engine reads the
   same file. The libc host installs the C library's pow, which is only for
   fractional exponents. */
static void test_pow_is_the_same_everywhere(void) {
    FILE *f = fopen("testdata/pow.txt", "r");
    CHECK(f != NULL);
    if (f == NULL) {
        return;
    }
    char line[128];
    int n = 0;
    int wrong = 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        if (line[0] == '#') {
            continue;
        }
        char *rest = NULL;
        uint64_t ab = strtoull(line, &rest, 16);
        long long e = strtoll(rest, &rest, 10);
        uint64_t want = strtoull(rest, NULL, 16);
        double a = 0;
        memcpy(&a, &ab, sizeof(a));
        start();
        char src[64];
        (void)snprintf(src, sizeof(src), "(pow a %lld)", e);
        filo_value v;
        memset(&v, 0, sizeof(v));
        uint64_t got = 0;
        if (filo_set_global(&CTX, "a", filo_num(a)) == FILO_OK && run(src, &v) == FILO_OK) {
            memcpy(&got, &v.u.num, sizeof(got));
        }
        bool nan_both = false;
        if (v.u.num != v.u.num && (want & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL &&
            (want & 0xFFFFFFFFFFFFFULL) != 0) {
            nan_both = true;
        }
        if (got != want && !nan_both) {
            if (wrong < 3) {
                printf("  pow(%a, %lld): %016llx, want %016llx\n", a, e, (unsigned long long)got,
                       (unsigned long long)want);
            }
            wrong++;
        }
        n++;
    }
    fclose(f);
    CHECK(n > 1000);
    CHECK(wrong == 0);
}

/* What a host builtin gets to compare and coerce with: filo_equal walks the
   whole value (the language's = is equal_walk, so the corpus never reaches
   the lists here), and the arg helpers fail with the core's own words. A
   run's values live until the next run, so each pair comes from one. */
static bool pair_equal(const char *pair_src) {
    filo_value v = {0};
    if (run(pair_src, &v) != FILO_OK || v.kind != FILO_TUPLE || v.u.seq.len != 2) {
        failures++;
        printf("FAIL: %s did not give a pair\n", pair_src);
        return false;
    }
    return filo_equal(&v.u.seq.items[0], &v.u.seq.items[1]);
}

static void test_host_compares_and_coerces(void) {
    start();
    CHECK(pair_equal(
        "(tuple (list 1 (list 2 \"x\") (tuple 3 #t)) (list 1 (list 2 \"x\") (tuple 3 #t)))"));
    CHECK(!pair_equal(
        "(tuple (list 1 (list 2 \"x\")) (list 1 (list 2 \"y\")))")); /* two levels down */
    CHECK(!pair_equal("(tuple (list 1 2) (list 1))"));               /* length */
    CHECK(!pair_equal("(tuple (list 1 2) (tuple 1 2))"));            /* kind */
    CHECK(pair_equal("(tuple (range 3) (list 0 1 2))")); /* no items vector behind a range */
    CHECK(pair_equal("(tuple \"\" \"\")") && !pair_equal("(tuple \"ab\" \"ac\")"));
    CHECK(!pair_equal("(tuple \"ab\" \"\")") && !pair_equal("(tuple #t 1)"));
    CHECK(pair_equal("(let ((f (fn () 1))) (tuple f f))"));
    CHECK(!pair_equal("(tuple (fn () 1) (fn () 1))"));

    filo_value nan = filo_num((double)NAN);
    filo_value zero = filo_num(0.0);
    filo_value minus_zero = filo_num(-0.0);
    CHECK(!filo_equal(&nan, &nan));
    CHECK(filo_equal(&zero, &minus_zero));

    filo_value ab = filo_cstring("ab");
    filo_str str = {0};
    CHECK(filo_arg_str(&CTX, &ab, &str) == FILO_OK && str.len == 2 &&
          memcmp(str.ptr, "ab", 2) == 0);
    CHECK(filo_arg_str(&CTX, &zero, &str) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "expected string, got number") != NULL);

    filo_value v = {0};
    filo_seq seq = {0};
    CHECK(run("(range 3)", &v) == FILO_OK);
    CHECK(filo_arg_list(&CTX, &v, &seq) == FILO_OK);
    CHECK(seq.len == 3 && seq.items != NULL &&
          seq.items[2].u.num == 2); /* made real for the host */
    CHECK(run("(tuple 1 2)", &v) == FILO_OK);
    CHECK(filo_arg_list(&CTX, &v, &seq) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "expected list, got tuple") != NULL);
}

/* ---- fast paths: the tree and the VM do the arithmetic builtins and the
   constants and locals in line; nothing they give may differ ---- */

/* What src gives, in the tree or as a unit: the value as text with its
   kind, or the builtin's own error, past the context the call adds. */
static void outcome(const char *src, bool vm, char *dst, size_t cap) {
    start();
    filo_value v = {0};
    int rc = FILO_ERR;
    if (vm) {
        const char *one[] = {src};
        size_t len = build(one, 1);
        const filo_unit *u = NULL;
        CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
        rc = filo_bc_run(&CTX, u, "e0", NULL, &v);
    } else {
        rc = run(src, &v);
    }
    if (rc != FILO_OK) {
        const char *msg = filo_error(&CTX);
        const char *own = strstr(msg, "in builtin");
        (void)snprintf(dst, cap, "error %s", own != NULL ? own : msg);
        return;
    }
    char text[128];
    size_t n = 0;
    CHECK(filo_value_text(&CTX, &v, text, sizeof(text), &n) == FILO_OK && n < sizeof(text));
    (void)snprintf(dst, cap, "%d %.*s", (int)v.kind, (int)n, text);
}

/* A builtin called as a value never takes the fast path, so it says what
   the fast path must give: -0, NaN, the infinities, remainders of either
   sign around 2^53, and values of the wrong kind. */
static void test_fast_arithmetic_is_the_builtins(void) {
    static const char *const vals[] = {
        "0",
        "(- 0)",
        "1",
        "-1",
        "2",
        "-2",
        "3",
        "-7",
        "7.5",
        "-7.5",
        "0.5",
        "1e308",
        "-1e308",
        "4.9e-324",
        "9007199254740991",
        "-9007199254740991",
        "9007199254740992",
        "(number \"inf\")",
        "(number \"-inf\")",
        "(number \"nan\")",
        "\"a\"",
        "#t",
    };
    static const char *const ops[] = {"+", "-", "*", "/", "%", "<", "<=", ">", ">=", "=", "!="};
    size_t nv = sizeof(vals) / sizeof(vals[0]);
    char fast[256];
    char slow[256];
    char want[128];
    char got[128];
    for (int vm = 0; vm < 2; vm++) {
        for (size_t o = 0; o < sizeof(ops) / sizeof(ops[0]); o++) {
            for (size_t i = 0; i < nv; i++) {
                for (size_t j = 0; j < nv; j++) {
                    (void)snprintf(fast, sizeof(fast),
                                   "(let ((a ((fn (q) q) %s)) (b ((fn (q) q) %s))) (%s a b))",
                                   vals[i], vals[j], ops[o]);
                    (void)snprintf(slow, sizeof(slow),
                                   "(let ((a ((fn (q) q) %s)) (b ((fn (q) q) %s)) (f ((fn (q) q) "
                                   "%s))) (f a b))",
                                   vals[i], vals[j], ops[o]);
                    outcome(fast, vm != 0, got, sizeof(got));
                    outcome(slow, vm != 0, want, sizeof(want));
                    if (strcmp(got, want) != 0) {
                        printf("FAIL %s (%s): %s, want %s\n", fast, vm != 0 ? "vm" : "tree", got,
                               want);
                        failures++;
                    }
                }
            }
        }
        for (size_t i = 0; i < nv; i++) {
            (void)snprintf(fast, sizeof(fast), "(let ((a ((fn (q) q) %s))) (not a))", vals[i]);
            (void)snprintf(slow, sizeof(slow),
                           "(let ((a ((fn (q) q) %s)) (f ((fn (q) q) not))) (f a))", vals[i]);
            outcome(fast, vm != 0, got, sizeof(got));
            outcome(slow, vm != 0, want, sizeof(want));
            if (strcmp(got, want) != 0) {
                printf("FAIL %s (%s): %s, want %s\n", fast, vm != 0 ? "vm" : "tree", got, want);
                failures++;
            }
        }
    }
}

static bool never_stop(void *user) {
    (void)user;
    return false;
}

/* What a run of src gave under limits: the value or the error, where, and
   the steps. */
static void run_record(const filo_host *host, const char *src, const filo_limits *limits, char *dst,
                       size_t cap) {
    filo_init(&CTX, host, persistent_mem, sizeof(persistent_mem), run_mem, sizeof(run_mem));
    filo_prog prog;
    CHECK(filo_compile(&CTX, (const uint8_t *)src, strlen(src), &prog) == FILO_OK);
    filo_value v = {0};
    int rc = filo_run(&CTX, &prog, limits, &v);
    uint32_t line = 0;
    uint32_t col = 0;
    bool at = filo_error_at(&CTX, &line, &col);
    char text[64] = {0};
    size_t n = 0;
    if (rc == FILO_OK) {
        CHECK(filo_value_text(&CTX, &v, text, sizeof(text), &n) == FILO_OK && n < sizeof(text));
    }
    (void)snprintf(dst, cap, "%d %u %.*s %s %d:%u:%u", rc, CTX.steps, (int)n, text,
                   rc == FILO_OK ? "" : filo_error(&CTX), at, line, col);
}

/* The tree takes a constant or a local in line only when nothing polls the
   run; with should_stop set, every node goes the long way. Each step limit,
   and the evaluation depth limit, must land on the same node either way. */
static void test_fast_leaves_step_as_nodes(void) {
    filo_host polled = filo_libc_host;
    polled.should_stop = never_stop;
    static const char *const srcs[] = {
        "(do (def fib (fn (n) (if (< n 2) n (+ (fib (- n 1)) (fib (- n 2)))))) (fib 6))",
        "(fold (fn (a x) (let ((y (* x 2))) (if (> y 4) (+ a y) a))) 0 (range 12))",
        "(do (def s (fn (n) (if (= n 0) 0 (+ n (s (- n 1)))))) (s 300))",
        "(do (def s (fn (n) (if (= n 0) 0 (+ (s (- n 1)) n)))) (s 300))",
        "(do (def s (fn (n) (if (= n 0) 0 (do (+ (s (- n 1)) n))))) (s 300))",
        "(do (def s (fn (n) (if (= n 0) 0 (do (do (- n (s (- n 1)))))))) (s 300))",
        "(fold (fn (a x) (+ a (* (- x 1) (+ x (% x 3))))) 0 (range 20))",
        "(fold (fn (a x) (+ (+ (+ (+ (+ a x) 1) 2) 3) (* x x))) 0 (range 20))",
        "(let ((x ((fn (q) q) 4))) (+ 1 (* 2 (- x (/ x 0)))))",
        "(let ((x ((fn (q) q) \"a\"))) (+ 1 (* 2 (- 3 x))))",
        "(let ((x ((fn (q) q) 4))) (< (+ x 1) (not (= x 4))))",
        "(do (def k 3) (def f (fn (x) (+ x k))) (def k \"a\") (list (f 1) k))",
        "(do (def g (fn () h)) (g) (def h 1))",
        "(do (f 1) (def f (fn (x) x)))",
    };
    char fast[FILO_ERROR_MAX + 128];
    char slow[FILO_ERROR_MAX + 128];
    for (size_t i = 0; i < sizeof(srcs) / sizeof(srcs[0]); i++) {
        filo_limits all = {0, 1000};
        run_record(&filo_libc_host, srcs[i], &all, fast, sizeof(fast));
        run_record(&polled, srcs[i], &all, slow, sizeof(slow));
        CHECK(strcmp(fast, slow) == 0);
        uint32_t steps = CTX.steps;
        for (uint32_t l = 1; l <= steps && l <= 2000; l++) {
            filo_limits lim = {l, 1000};
            run_record(&filo_libc_host, srcs[i], &lim, fast, sizeof(fast));
            run_record(&polled, srcs[i], &lim, slow, sizeof(slow));
            if (strcmp(fast, slow) != 0) {
                printf("FAIL %s at %u steps: %s, want %s\n", srcs[i], l, fast, slow);
                failures++;
                break;
            }
        }
    }
    /* arithmetic at the bottom of a recursion, the depth limit falling on
       each of its levels in turn */
    static const char *const wraps[][2] = {
        {"", ""},
        {"(do ", ")"},
        {"(do (do ", "))"},
        {"(do (do (do ", ")))"},
    };
    char src[256];
    for (int k = 160; k < 175; k++) {
        for (size_t w = 0; w < sizeof(wraps) / sizeof(wraps[0]); w++) {
            (void)snprintf(
                src, sizeof(src),
                "(do (def s (fn (n) (if (= n 0) (+ (* (+ n 1) (- 2 n)) (- n (* n 3))) (+ 1 "
                "(s (- n 1)))))) %s(s %d)%s)",
                wraps[w][0], k, wraps[w][1]);
            filo_limits all = {0, 1000};
            run_record(&filo_libc_host, src, &all, fast, sizeof(fast));
            run_record(&polled, src, &all, slow, sizeof(slow));
            if (strcmp(fast, slow) != 0) {
                printf("FAIL %s: %s, want %s\n", src, fast, slow);
                failures++;
            }
        }
    }
}

/* The fast path's failing argument carries the context the builtin call
   gives it. */
static void test_fast_argument_errors_say_which(void) {
    start();
    filo_value v = {0};
    CHECK(run("(let ((x ((fn (q) q) 1))) (+ x (head (list))))", &v) == FILO_ERR);
    CHECK(strstr(filo_error(&CTX), "while evaluating arguments for \"+\": argument 1: ") != NULL);
}

/* A call's slots past its arguments start out empty, as a debugger shows
   them, even where an earlier run left values in the arena. */
static void test_paused_calls_start_with_empty_slots(void) {
    start();
    const char *src[] = {"(def g (fn (x) (let ((y (* x 2)) (z (+ x 1))) (+ y z)))) (g 3)"};
    size_t len = build(src, 1);
    const filo_unit *u = NULL;
    CHECK(filo_bc_load(&CTX, unit_buf, len, &u) == FILO_OK);
    filo_value v = {0};
    CHECK(run("(length (map (fn (x) (+ x 0.5)) (range 3000)))", &v) == FILO_OK);
    CHECK(filo_bc_begin(&CTX, u, "e0", NULL) == FILO_PAUSED);
    filo_bc_frame fr[4];
    CHECK(filo_bc_frames(&CTX, fr, 4) == 1);
    uint32_t entry = fr[0].fn;
    bool inside = false;
    int rc = FILO_PAUSED;
    while (rc == FILO_PAUSED) {
        uint32_t n = filo_bc_frames(&CTX, fr, 4);
        if (n == 2 && fr[0].fn != entry && fr[0].nslots == 3) {
            inside = true;
            double y = fr[0].slots[1].u.num;
            double z = fr[0].slots[2].u.num;
            CHECK(fr[0].slots[1].kind == FILO_NUMBER && (y == 0 || y == 6));
            CHECK(fr[0].slots[2].kind == FILO_NUMBER && (z == 0 || z == 4));
        }
        rc = filo_bc_resume(&CTX, 1, &v);
    }
    CHECK(rc == FILO_OK && v.u.num == 10 && inside);
}

int main(void) {
    test_host_compares_and_coerces();
    filo_libc_install();
    test_pow_is_the_same_everywhere();
    test_globals_cross_both_ways();
    test_globals_that_do_not_fit_leave_no_trace();
    test_rewritten_globals_do_not_fill_the_arena();
    test_seal_refuses_new_globals();
    test_seal_is_off_until_asked();
    test_symbol_table_is_bounded();
    test_bundle_carries_units_whole();
    test_errors_say_where();
    test_constants_fold_as_on_go();
    test_runs_pause_and_resume();
    test_paused_runs_show_their_calls();
    test_host_calls_a_script_function();
    test_keep_holds_one_result();
    test_grant_steps();
    test_exit_reaches_the_host_as_a_value();
    test_math_registers_only_what_the_host_backs();
    test_limits_are_enforced();
    test_bc_short_buffer_says_the_size();
    test_bc_refuses_a_damaged_unit();
    test_bc_missing_builtin_fails_the_load();
    test_bc_load_names_all_that_is_missing();
    test_bc_declares_without_loading();
    test_bundle_members_by_position();
    test_out_of_memory_names_the_arena();
    test_builtins_are_values();
    test_bc_globals_read_only_are_externs();
    test_bc_functions_resolve_whatever_their_origin();
    test_bc_entries_share_globals();
    test_bc_persists_what_closures_read();
    test_bc_and_ir_call_each_other();
    test_bc_sealed_context_refuses_unknown_globals();
    test_fast_arithmetic_is_the_builtins();
    test_fast_leaves_step_as_nodes();
    test_fast_argument_errors_say_which();
    test_paused_calls_start_with_empty_slots();
    if (failures > 0) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("api tests passed\n");
    return 0;
}
