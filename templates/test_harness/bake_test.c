#include "bake_test.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <io.h>
#include <windows.h>
#endif

#define BAKE_TEST_PARAM_MAX (128)
#define BAKE_TEST_EMPTY (2)
#define BAKE_TEST_QUARANTINED (3)
#define BAKE_TEST_DEFAULT_TIMEOUT (60.0)
#define BAKE_TEST_WAIT_SLICE_MS (200)
#define BAKE_TEST_INTERRUPT_GRACE (5.0)
#define BAKE_COLOR_GREEN "\033[32m"
#define BAKE_COLOR_YELLOW "\033[33m"
#define BAKE_COLOR_RED "\033[31m"
#define BAKE_COLOR_RESET "\033[0m"

static bake_test_suite *g_current_suite = NULL;
static bake_test_case *g_current_case = NULL;
static bool g_expect_abort = false;
static bool g_failed = false;
static bool g_flaky = false;
static bool g_trace = false;
static const char *g_cli_params[BAKE_TEST_PARAM_MAX];
static int g_cli_param_count = 0;
static char **g_failed_tests = NULL;
static int g_failed_test_count = 0;
static int g_failed_test_cap = 0;
static const char *g_json_path = NULL;
static const char *g_ignore_path = NULL;
static FILE *g_events = NULL;
static double g_cli_timeout = 0;
static bool g_cli_timeout_set = false;
static int g_timeout_count = 0;

typedef struct bake_test_result_t {
    char *suite;
    char *testcase;
    char *params;
    const char *status;
    int signal;
    double elapsed;
} bake_test_result_t;

typedef struct bake_case_exit_t {
    bool crashed;
    int signal;
    long long exit_code;
} bake_case_exit_t;

static bake_test_result_t *g_results = NULL;
static int g_result_count = 0;
static int g_result_cap = 0;

typedef struct bake_test_ignored_t {
    char *suite;
    char *testcase;
    char *params;
} bake_test_ignored_t;

static bake_test_ignored_t *g_ignored = NULL;
static int g_ignored_count = 0;
static int g_ignored_cap = 0;
#if !defined(_WIN32)
static pthread_mutex_t g_failed_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

static void bake_failed_lock(void) {
#if !defined(_WIN32)
    pthread_mutex_lock(&g_failed_lock);
#endif
}

static void bake_failed_unlock(void) {
#if !defined(_WIN32)
    pthread_mutex_unlock(&g_failed_lock);
#endif
}

static bool bake_use_colors(void) {
    static int initialized = 0;
    static bool enabled = false;
    if (initialized) {
        return enabled;
    }

    const char *no_color = getenv("NO_COLOR");
    if (no_color && no_color[0]) {
        initialized = 1;
        return false;
    }

    const char *force_color = getenv("BAKE_TEST_COLOR");
    if (force_color && force_color[0]) {
        enabled = true;
        initialized = 1;
        return true;
    }

#if defined(_WIN32)
    enabled = _isatty(_fileno(stdout)) != 0;
#else
    enabled = isatty(STDOUT_FILENO) != 0;
#endif
    initialized = 1;
    return enabled;
}

static bool bake_env_flag(const char *name, bool default_value) {
    const char *value = getenv(name);
    if (!value || !value[0]) {
        return default_value;
    }
    return strcmp(value, "0") != 0;
}

static bool bake_log_pass(void) {
    return bake_env_flag("BAKE_TEST_LOG_PASS", true);
}

static bool bake_log_skip(void) {
    return bake_env_flag("BAKE_TEST_LOG_SKIP", true);
}

static bool bake_log_fail(void) {
    return bake_env_flag("BAKE_TEST_LOG_FAIL", true);
}

static bool bake_status_failed(const char *status) {
    return status && (!strcmp(status, "fail") || !strcmp(status, "crash") ||
        !strcmp(status, "timeout") || !strcmp(status, "error"));
}

static void bake_export_colors(void) {
    if (!bake_use_colors()) {
        return;
    }
#if defined(_WIN32)
    _putenv_s("BAKE_TEST_COLOR", "1");
#else
    setenv("BAKE_TEST_COLOR", "1", 1);
#endif
}

static const char* bake_host_os(void) {
#if defined(_WIN32)
    return "Windows";
#elif defined(__EMSCRIPTEN__)
    return "Emscripten";
#elif defined(__APPLE__)
    return "Darwin";
#elif defined(__linux__)
    return "Linux";
#else
    return "unknown";
#endif
}

static const char* bake_host_arch(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "x64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#elif defined(__wasm32__)
    return "wasm32";
#elif defined(__arm__) || defined(_M_ARM)
    return "arm";
#else
    return "unknown";
#endif
}

static const char* bake_file_name(const char *file) {
    const char *name = file;
    for (const char *p = file; *p; p++) {
        if (*p == '/' || *p == '\\') {
            name = p + 1;
        }
    }
    return name;
}

static void bake_print_status(const char *status, const char *color) {
    if (color && bake_use_colors()) {
        printf("%s%s%s", color, status, BAKE_COLOR_RESET);
    } else {
        fputs(status, stdout);
    }
}

static const char* bake_debug_exec(const char *exec) {
    const char *test_path = strstr(exec, "/test/");
    if (test_path) {
        return test_path + 1;
    }
    test_path = strstr(exec, "\\test\\");
    if (test_path) {
        return test_path + 1;
    }
    return exec;
}

static void bake_append_suite_params(char *buf, size_t size, bake_test_suite *suite) {
    if (!suite || !suite->param_count || !size) {
        return;
    }

    size_t off = 0;
    int n = snprintf(buf + off, size - off, " [ ");
    if (n < 0 || (size_t)n >= (size - off)) {
        return;
    }
    off += (size_t)n;

    for (uint32_t i = 0; i < suite->param_count; i++) {
        bake_test_param *param = &suite->params[i];
        const char *value = "";
        if (param->value_cur >= 0 && param->value_cur < param->value_count) {
            value = param->values[param->value_cur];
        }
        n = snprintf(buf + off, size - off, "%s%s: %s",
            i ? ", " : "", param->name ? param->name : "", value ? value : "");
        if (n < 0 || (size_t)n >= (size - off)) {
            return;
        }
        off += (size_t)n;
    }

    snprintf(buf + off, size - off, " ]");
}

static void bake_print_debug_command(const char *exec, bake_test_suite *suite, bake_test_case *tc) {
    printf("To run/debug your test, do:\n");
    printf("export $(bake env)\n");
    printf("%s %s.%s", bake_debug_exec(exec), suite->id, tc->id);
    for (int p = 0; p < g_cli_param_count; p++) {
        printf(" --param %s", g_cli_params[p]);
    }
    for (uint32_t p = 0; p < suite->param_count; p++) {
        bake_test_param *param = &suite->params[p];
        bool cli_override = false;
        for (int i = 0; i < g_cli_param_count; i++) {
            size_t len = strlen(param->name);
            if (!strncmp(g_cli_params[i], param->name, len) && g_cli_params[i][len] == '=') {
                cli_override = true;
                break;
            }
        }
        if (cli_override) {
            continue;
        }
        if (param->value_cur < 0 || param->value_cur >= param->value_count) {
            continue;
        }
        printf(" --param %s=%s", param->name, param->values[param->value_cur]);
    }
    printf("\n\n");
}

static void bake_record_failure(
    const char *suite_id,
    const char *case_id,
    const char *param_str,
    const char *reason)
{
    char name[1024];
    snprintf(name, sizeof(name), "%s.%s%s%s%s%s",
        suite_id, case_id, param_str ? param_str : "",
        reason ? " (" : "", reason ? reason : "", reason ? ")" : "");

    size_t len = strlen(name) + 1;
    char *copy = malloc(len);
    if (!copy) {
        return;
    }
    memcpy(copy, name, len);

    bake_failed_lock();
    if (g_failed_test_count == g_failed_test_cap) {
        int cap = g_failed_test_cap ? (g_failed_test_cap * 2) : 16;
        char **tmp = realloc(g_failed_tests, (size_t)cap * sizeof(char*));
        if (!tmp) {
            bake_failed_unlock();
            free(copy);
            return;
        }
        g_failed_tests = tmp;
        g_failed_test_cap = cap;
    }
    g_failed_tests[g_failed_test_count ++] = copy;
    bake_failed_unlock();
}

static double bake_time_now(void) {
#if defined(_WIN32)
    LARGE_INTEGER freq, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}

static char* bake_strdup(const char *str) {
    size_t len = strlen(str) + 1;
    char *copy = malloc(len);
    if (copy) {
        memcpy(copy, str, len);
    }
    return copy;
}

static void bake_record_result(
    const char *suite_id,
    const char *case_id,
    const char *param_str,
    const char *status,
    int signal,
    double elapsed)
{
    if (!g_json_path) {
        return;
    }

    if (!bake_status_failed(status) &&
        bake_env_flag("BAKE_TEST_REPORT_FAILURE_ONLY", false))
    {
        return;
    }

    bake_failed_lock();
    if (g_result_count == g_result_cap) {
        int cap = g_result_cap ? (g_result_cap * 2) : 64;
        bake_test_result_t *tmp = realloc(g_results, (size_t)cap * sizeof(bake_test_result_t));
        if (!tmp) {
            bake_failed_unlock();
            return;
        }
        g_results = tmp;
        g_result_cap = cap;
    }
    bake_test_result_t *r = &g_results[g_result_count ++];
    r->suite = bake_strdup(suite_id);
    r->testcase = bake_strdup(case_id);
    r->params = bake_strdup(param_str ? param_str : "");
    r->status = status;
    r->signal = signal;
    r->elapsed = elapsed;
    bake_failed_unlock();
}

static void bake_json_string_n(FILE *f, const char *str, size_t size) {
    fputc('"', f);
    for (const char *p = str, *end = str + size; p < end; p++) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', f);
            fputc(*p, f);
        } else if ((unsigned char)*p < 0x20) {
            fprintf(f, "\\u%04x", (unsigned char)*p);
        } else {
            fputc(*p, f);
        }
    }
    fputc('"', f);
}

static void bake_json_string(FILE *f, const char *str) {
    str = str ? str : "";
    bake_json_string_n(f, str, strlen(str));
}

#define BAKE_EVENT_LOG_MAX (64 * 1024)

/* Writes one line of the --events stream: a case started, or ended with its status,
 * wall-clock time and output (at most BAKE_EVENT_LOG_MAX bytes of it). Every line is
 * flushed, so a reader following the file sees each case as it happens. Callers that
 * run on several threads hold one lock around it. */
static void bake_write_event(
    const char *event,
    const char *suite_id,
    const char *case_id,
    const char *param_str,
    const char *status,
    double elapsed,
    const char *log,
    size_t log_size)
{
    if (!g_events) {
        return;
    }

    fputs("{\"event\": ", g_events); bake_json_string(g_events, event);
    fputs(", \"suite\": ", g_events); bake_json_string(g_events, suite_id);
    fputs(", \"case\": ", g_events); bake_json_string(g_events, case_id);
    if (param_str && param_str[0]) {
        fputs(", \"params\": ", g_events); bake_json_string(g_events, param_str);
    }
    if (status) {
        fputs(", \"status\": ", g_events); bake_json_string(g_events, status);
        fprintf(g_events, ", \"elapsed\": %.6f", elapsed);
    }
    if (log && log_size) {
        size_t size = log_size > BAKE_EVENT_LOG_MAX ? BAKE_EVENT_LOG_MAX : log_size;
        fputs(", \"log\": ", g_events); bake_json_string_n(g_events, log, size);
        if (size < log_size) {
            fputs(", \"truncated\": true", g_events);
        }
    }
    fputs("}\n", g_events);
    fflush(g_events);
}

static int bake_write_json_report(
    const char *test_id,
    int pass,
    int fail,
    int empty,
    double elapsed)
{
    if (!g_json_path) {
        return 0;
    }

    FILE *f = fopen(g_json_path, "w");
    if (!f) {
        printf("failed to open json report '%s': %s\n", g_json_path, strerror(errno));
        return -1;
    }

    time_t now = time(NULL);
    char stamp[64] = {0};
    strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));

    fputs("{\n", f);
    fputs("  \"project\": ", f); bake_json_string(f, test_id); fputs(",\n", f);
    fputs("  \"timestamp\": ", f); bake_json_string(f, stamp); fputs(",\n", f);
    fputs("  \"host\": {\"os\": ", f); bake_json_string(f, bake_host_os());
    fputs(", \"arch\": ", f); bake_json_string(f, bake_host_arch()); fputs("},\n", f);
    fprintf(f, "  \"pass\": %d,\n  \"fail\": %d,\n  \"empty\": %d,\n  \"timeout\": %d,\n",
        pass, fail, empty, g_timeout_count);
    fprintf(f, "  \"elapsed\": %.6f,\n", elapsed);
    fputs("  \"tests\": [\n", f);
    for (int i = 0; i < g_result_count; i++) {
        bake_test_result_t *r = &g_results[i];
        fputs("    {\"suite\": ", f); bake_json_string(f, r->suite);
        fputs(", \"case\": ", f); bake_json_string(f, r->testcase);
        if (r->params && r->params[0]) {
            fputs(", \"params\": ", f); bake_json_string(f, r->params);
        }
        fputs(", \"status\": ", f); bake_json_string(f, r->status);
        if (r->signal) {
            fprintf(f, ", \"signal\": %d", r->signal);
        }
        fprintf(f, ", \"elapsed\": %.6f}%s\n", r->elapsed, (i + 1) < g_result_count ? "," : "");
        free(r->suite);
        free(r->testcase);
        free(r->params);
    }
    fputs("  ]\n}\n", f);
    fclose(f);

    free(g_results);
    g_results = NULL;
    g_result_count = 0;
    g_result_cap = 0;
    return 0;
}

static char* bake_file_read(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }

    char *text = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long size = ftell(f);
        if (size >= 0) {
            rewind(f);
            text = malloc((size_t)size + 1);
            if (text) {
                size_t read = fread(text, 1, (size_t)size, f);
                text[read] = '\0';
            }
        }
    }

    fclose(f);
    return text;
}

static char* bake_json_scan_string(const char *key, const char *end) {
    const char *value = strchr(key, ':');
    if (!value || value >= end) {
        return NULL;
    }
    value ++;
    while (*value == ' ' || *value == '\t' || *value == '\n' || *value == '\r') {
        value ++;
    }
    if (*value != '"') {
        return NULL;
    }
    value ++;

    size_t len = 0;
    char *out = malloc(strlen(value) + 1);
    if (!out) {
        return NULL;
    }
    while (*value && *value != '"') {
        if (*value == '\\' && value[1]) {
            value ++;
            if (*value == 'u' && strlen(value) >= 5) {
                char hex[5] = { value[1], value[2], value[3], value[4], '\0' };
                out[len ++] = (char)strtol(hex, NULL, 16);
                value += 5;
                continue;
            }
            switch (*value) {
            case 'n': out[len ++] = '\n'; break;
            case 't': out[len ++] = '\t'; break;
            case 'r': out[len ++] = '\r'; break;
            default: out[len ++] = *value; break;
            }
            value ++;
            continue;
        }
        out[len ++] = *value ++;
    }
    out[len] = '\0';
    return out;
}

static const char* bake_json_find_key(const char *ptr, const char *end, const char *key) {
    const char *found = strstr(ptr, key);
    return found && found < end ? found : NULL;
}

static int bake_ignore_load(const char *path, const char *test_id) {
    char *text = bake_file_read(path);
    if (!text) {
        printf("failed to read report '%s': %s\n", path, strerror(errno));
        return -1;
    }

    char *project = NULL;
    const char *ptr = text;
    while (true) {
        const char *project_key = strstr(ptr, "\"project\"");
        const char *suite_key = strstr(ptr, "\"suite\"");
        if (!project_key && !suite_key) {
            break;
        }

        if (project_key && (!suite_key || project_key < suite_key)) {
            free(project);
            project = bake_json_scan_string(project_key, project_key + strlen(project_key));
            ptr = project_key + 1;
            continue;
        }

        const char *end = strchr(suite_key, '}');
        if (!end) {
            break;
        }
        ptr = end;

        if (project && strcmp(project, test_id)) {
            continue;
        }

        const char *case_key = bake_json_find_key(suite_key, end, "\"case\"");
        const char *status_key = bake_json_find_key(suite_key, end, "\"status\"");
        const char *params_key = bake_json_find_key(suite_key, end, "\"params\"");
        if (!case_key || !status_key) {
            continue;
        }

        char *status = bake_json_scan_string(status_key, end);
        bool failed = bake_status_failed(status);
        free(status);
        if (!failed) {
            continue;
        }

        if (g_ignored_count == g_ignored_cap) {
            int cap = g_ignored_cap ? (g_ignored_cap * 2) : 16;
            bake_test_ignored_t *tmp = realloc(g_ignored, (size_t)cap * sizeof(bake_test_ignored_t));
            if (!tmp) {
                break;
            }
            g_ignored = tmp;
            g_ignored_cap = cap;
        }

        bake_test_ignored_t *entry = &g_ignored[g_ignored_count ++];
        entry->suite = bake_json_scan_string(suite_key, end);
        entry->testcase = bake_json_scan_string(case_key, end);
        entry->params = params_key ? bake_json_scan_string(params_key, end) : bake_strdup("");
    }

    free(project);
    free(text);
    return 0;
}

static bool bake_ignored(const char *suite_id, const char *case_id, const char *param_str) {
    for (int i = 0; i < g_ignored_count; i++) {
        bake_test_ignored_t *entry = &g_ignored[i];
        if (entry->suite && entry->testcase && entry->params &&
            !strcmp(entry->suite, suite_id) && !strcmp(entry->testcase, case_id) &&
            !strcmp(entry->params, param_str ? param_str : ""))
        {
            return true;
        }
    }
    return false;
}

static void bake_print_failed_tests(void) {
    if (!g_failed_test_count) {
        return;
    }

    if (!bake_log_fail()) {
        for (int i = 0; i < g_failed_test_count; i++) {
            free(g_failed_tests[i]);
        }
        free(g_failed_tests);
        g_failed_tests = NULL;
        g_failed_test_count = 0;
        g_failed_test_cap = 0;
        return;
    }

    printf("\n");
    bake_print_status("FAIL", BAKE_COLOR_RED);
    printf(": %d test case%s failed:\n", g_failed_test_count, g_failed_test_count == 1 ? "" : "s");
    for (int i = 0; i < g_failed_test_count; i++) {
        printf(" - %s\n", g_failed_tests[i]);
        free(g_failed_tests[i]);
    }

    free(g_failed_tests);
    g_failed_tests = NULL;
    g_failed_test_count = 0;
    g_failed_test_cap = 0;
}

static void bake_print_trace(const char *suite_id, const char *case_id, const char *param_str) {
    printf("RUN %s.%s%s\n", suite_id, case_id, param_str ? param_str : "");
    fflush(stdout);
}

static bool bake_suite_report_enabled(int fail, int empty) {
    return bake_log_pass() || (fail && bake_log_fail()) ||
        (empty && bake_log_skip());
}

static void bake_print_report(const char *test_id, const char *suite_id, const char *param_str, int pass, int fail, int empty) {
    bake_print_status("PASS", BAKE_COLOR_GREEN);
    printf(":%3d, ", pass);
    bake_print_status("FAIL", fail ? BAKE_COLOR_RED : NULL);
    printf(":%3d, ", fail);
    bake_print_status("EMPTY", empty ? BAKE_COLOR_YELLOW : NULL);
    printf(":%3d (%s.%s%s)\n", empty, test_id, suite_id, param_str ? param_str : "");
}

static bool bake_char_is_space(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

static void bake_free_argv(char **argv, int argc) {
    if (!argv) {
        return;
    }
    for (int i = 0; i < argc; i++) {
        free(argv[i]);
    }
    free(argv);
}

static int bake_parse_cmd(const char *cmd, char ***argv_out, int *argc_out) {
    int argc = 0;
    int cap = 8;
    char **argv = calloc((size_t)cap, sizeof(char*));
    if (!argv) {
        return -1;
    }

    const char *p = cmd;
    while (*p) {
        while (*p && bake_char_is_space(*p)) {
            p++;
        }
        if (!*p) {
            break;
        }

        int tcap = 128;
        int tlen = 0;
        char *tok = malloc((size_t)tcap);
        if (!tok) {
            bake_free_argv(argv, argc);
            return -1;
        }

        while (*p && !bake_char_is_space(*p)) {
            if (*p == '"' || *p == '\'') {
                char quote = *p++;
                while (*p && *p != quote) {
                    if (*p == '\\' && p[1] && quote == '"') {
                        p++;
                    }
                    if ((tlen + 2) >= tcap) {
                        tcap *= 2;
                        char *tmp = realloc(tok, (size_t)tcap);
                        if (!tmp) {
                            free(tok);
                            bake_free_argv(argv, argc);
                            return -1;
                        }
                        tok = tmp;
                    }
                    tok[tlen++] = *p++;
                }
                if (*p == quote) {
                    p++;
                }
                continue;
            }

            if (*p == '\\' && p[1]) {
                p++;
            }

            if ((tlen + 2) >= tcap) {
                tcap *= 2;
                char *tmp = realloc(tok, (size_t)tcap);
                if (!tmp) {
                    free(tok);
                    bake_free_argv(argv, argc);
                    return -1;
                }
                tok = tmp;
            }
            tok[tlen++] = *p++;
        }

        tok[tlen] = '\0';
        if ((argc + 2) >= cap) {
            cap *= 2;
            char **tmp = realloc(argv, (size_t)cap * sizeof(char*));
            if (!tmp) {
                free(tok);
                bake_free_argv(argv, argc);
                return -1;
            }
            argv = tmp;
        }
        argv[argc++] = tok;
    }

    if (!argc) {
        bake_free_argv(argv, argc);
        return -1;
    }
    argv[argc] = NULL;
    *argv_out = argv;
    *argc_out = argc;
    return 0;
}

static double bake_case_timeout(const bake_test_suite *suite) {
    if (g_cli_timeout_set) {
        return g_cli_timeout;
    }
    if (suite && suite->timeout > 0) {
        return suite->timeout;
    }
    return BAKE_TEST_DEFAULT_TIMEOUT;
}

#if !defined(_WIN32)
static volatile sig_atomic_t g_interrupt_signal = 0;

static void bake_on_interrupt(int sig) {
    g_interrupt_signal = sig;
}

static void bake_interrupt_install(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = bake_on_interrupt;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

static bool bake_interrupted(void) {
    return g_interrupt_signal != 0;
}

static void bake_interrupt_exit(void) {
    int sig = g_interrupt_signal;
    if (!sig) {
        return;
    }
    fflush(stdout);
    signal(sig, SIG_DFL);
    raise(sig);
}

static int bake_wait_for_child(
    pid_t pid,
    int wait_fd,
    double timeout,
    bool group,
    bool *timed_out,
    int *status_out)
{
    double start = bake_time_now();
    double interrupted_at = 0;
    bool killed = false;

    for (;;) {
        int status = 0;
        pid_t rc = waitpid(pid, &status, WNOHANG);
        if (rc == pid) {
            *status_out = status;
            return 0;
        }
        if (rc < 0 && errno != EINTR) {
            return -1;
        }

        if (g_interrupt_signal && !killed) {
            if (!interrupted_at) {
                interrupted_at = bake_time_now();
                kill(group ? -pid : pid, g_interrupt_signal);
            } else if ((bake_time_now() - interrupted_at) > BAKE_TEST_INTERRUPT_GRACE) {
                killed = true;
                kill(group ? -pid : pid, SIGKILL);
            }
        }

        int wait_ms = BAKE_TEST_WAIT_SLICE_MS;
        if (timeout > 0 && !killed) {
            double remaining = timeout - (bake_time_now() - start);
            if (remaining <= 0) {
                killed = true;
                if (timed_out) {
                    *timed_out = true;
                }
                if (group) {
                    kill(-pid, SIGKILL);
                } else {
                    kill(pid, SIGKILL);
                }
                continue;
            }
            if ((remaining * 1000.0) < (double)wait_ms) {
                wait_ms = (int)(remaining * 1000.0) + 1;
            }
        }

        struct pollfd pfd = { .fd = wait_fd, .events = POLLIN, .revents = 0 };
        if (interrupted_at && wait_ms > 50) {
            wait_ms = 50;
        }
        int poll_rc = poll(&pfd, 1, wait_ms);
        if (poll_rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (!poll_rc) {
            continue;
        }

        char buf[64];
        ssize_t count = read(wait_fd, buf, sizeof(buf));
        if (count > 0) {
            continue;
        }
        if (count < 0 && (errno == EINTR || errno == EAGAIN)) {
            continue;
        }

        for (;;) {
            pid_t wait_rc = waitpid(pid, &status, 0);
            if (wait_rc == pid) {
                *status_out = status;
                return 0;
            }
            if (wait_rc < 0 && errno == EINTR) {
                continue;
            }
            return -1;
        }
    }
}
#else
static bool bake_interrupted(void) {
    return false;
}

static void bake_interrupt_install(void) {
}

static void bake_interrupt_exit(void) {
}
#endif

static int bake_run_subprocess_to_stream(
    const char *cmd,
    FILE *stream,
    double timeout,
    bool *timed_out,
    bake_case_exit_t *exit_out)
{
#if defined(_WIN32)
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);

    HANDLE child_input = NULL;
    HANDLE child_output = NULL;
    BOOL inherit_handles = FALSE;
    if (stream) {
        int stream_fd = _fileno(stream);
        intptr_t stream_handle = stream_fd >= 0 ? _get_osfhandle(stream_fd) : -1;
        if (stream_handle == -1 || !DuplicateHandle(
            GetCurrentProcess(), (HANDLE)stream_handle,
            GetCurrentProcess(), &child_output, 0, TRUE,
            DUPLICATE_SAME_ACCESS))
        {
            return -1;
        }
        HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
        if (input == NULL || input == INVALID_HANDLE_VALUE || !DuplicateHandle(
            GetCurrentProcess(), input, GetCurrentProcess(),
            &child_input, 0, TRUE, DUPLICATE_SAME_ACCESS))
        {
            SECURITY_ATTRIBUTES attributes = {
                sizeof(SECURITY_ATTRIBUTES), NULL, TRUE
            };
            child_input = CreateFileA(
                "NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                &attributes, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (child_input == INVALID_HANDLE_VALUE) {
                CloseHandle(child_output);
                return -1;
            }
        }
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdInput = child_input;
        si.hStdOutput = child_output;
        si.hStdError = child_output;
        inherit_handles = TRUE;
    }

    char *cmd_copy = _strdup(cmd);
    if (!cmd_copy) {
        if (child_input) {
            CloseHandle(child_input);
        }
        if (child_output) {
            CloseHandle(child_output);
        }
        return -1;
    }

    HANDLE job = CreateJobObjectA(NULL, NULL);
    BOOL ok = CreateProcessA(
        NULL, cmd_copy, NULL, NULL, inherit_handles, CREATE_SUSPENDED,
        NULL, NULL, &si, &pi);
    free(cmd_copy);
    if (child_input) {
        CloseHandle(child_input);
    }
    if (child_output) {
        CloseHandle(child_output);
    }
    if (!ok) {
        if (job) {
            CloseHandle(job);
        }
        return -1;
    }

    if (job) {
        AssignProcessToJobObject(job, pi.hProcess);
    }
    ResumeThread(pi.hThread);

    DWORD wait_ms = INFINITE;
    if (timeout > 0) {
        double ms = timeout * 1000.0;
        wait_ms = (ms >= (double)INFINITE) ? (INFINITE - 1) : (DWORD)ms;
    }

    DWORD wait_rc = WaitForSingleObject(pi.hProcess, wait_ms);
    if (wait_rc == WAIT_TIMEOUT) {
        if (timed_out) {
            *timed_out = true;
        }
        if (job) {
            TerminateJobObject(job, 1);
        } else {
            TerminateProcess(pi.hProcess, 1);
        }
        wait_rc = WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (job) {
            CloseHandle(job);
        }
        return -1;
    }

    if (wait_rc != WAIT_OBJECT_0) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (job) {
            CloseHandle(job);
        }
        return -1;
    }

    DWORD exit_code = 0;
    BOOL have_code = GetExitCodeProcess(pi.hProcess, &exit_code);

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (job) {
        CloseHandle(job);
    }
    if (!have_code) {
        return -1;
    }
    if (exit_out && exit_code >= 0xC0000000u) {
        exit_out->crashed = true;
        exit_out->exit_code = (long long)exit_code;
    }
    return (int)exit_code;
#else
    char **argv = NULL;
    int argc = 0;
    if (bake_parse_cmd(cmd, &argv, &argc) != 0) {
        return -1;
    }

    int stream_fd = -1;
    if (stream) {
        stream_fd = fileno(stream);
        if (stream_fd < 0) {
            bake_free_argv(argv, argc);
            return -1;
        }
    }

    int wait_pipe[2];
    if (pipe(wait_pipe) != 0) {
        bake_free_argv(argv, argc);
        return -1;
    }

    fcntl(wait_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(wait_pipe[1], F_SETFD, FD_CLOEXEC);

    pid_t pid = fork();
    if (pid < 0) {
        close(wait_pipe[0]);
        close(wait_pipe[1]);
        bake_free_argv(argv, argc);
        return -1;
    }

    if (pid == 0) {
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        close(wait_pipe[0]);
        setpgid(0, 0);
        fcntl(wait_pipe[1], F_SETFD, 0);
        if (stream_fd >= 0) {
            if (dup2(stream_fd, STDOUT_FILENO) < 0 ||
                dup2(stream_fd, STDERR_FILENO) < 0)
            {
                _exit(127);
            }
        }
        execvp(argv[0], argv);
        _exit(127);
    }

    bake_free_argv(argv, argc);
    close(wait_pipe[1]);

    bool group = setpgid(pid, pid) == 0 || errno == EACCES;

    int status = 0;
    int wait_rc = bake_wait_for_child(
        pid, wait_pipe[0], timeout, group, timed_out, &status);
    close(wait_pipe[0]);

    if (wait_rc != 0) {
        return -1;
    }

    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (exit_out && WIFSIGNALED(status)) {
        exit_out->crashed = true;
        exit_out->signal = WTERMSIG(status);
    }
    return -1;
#endif
}

static int bake_run_subprocess(
    const char *cmd,
    double timeout,
    bool *timed_out,
    bake_case_exit_t *exit_out)
{
    return bake_run_subprocess_to_stream(cmd, NULL, timeout, timed_out, exit_out);
}

static void bake_set_failure(const char *file, int line, const char *msg) {
    g_failed = true;
    if (g_current_suite && g_current_case) {
        bake_print_status("FAIL", BAKE_COLOR_RED);
        printf(": %s.%s: %s:", g_current_suite->id, g_current_case->id, bake_file_name(file));
    } else {
        bake_print_status("FAIL", BAKE_COLOR_RED);
        printf(": %s:", file);
    }
    if (bake_use_colors()) {
        printf("%s%d%s", BAKE_COLOR_GREEN, line, BAKE_COLOR_RESET);
    } else {
        printf("%d", line);
    }
    printf(": %s\n", msg);
}

static const char* bake_lookup_param(const char *name) {
    size_t len = strlen(name);
    for (int i = 0; i < g_cli_param_count; i++) {
        const char *p = g_cli_params[i];
        if (!strncmp(p, name, len) && p[len] == '=') {
            return p + len + 1;
        }
    }

    if (g_current_suite) {
        for (uint32_t i = 0; i < g_current_suite->param_count; i++) {
            bake_test_param *param = &g_current_suite->params[i];
            if (!strcmp(param->name, name)) {
                if (param->value_cur >= 0 && param->value_cur < param->value_count) {
                    return param->values[param->value_cur];
                }
            }
        }
    }

    return NULL;
}

const char* test_param(const char *name) {
    return bake_lookup_param(name);
}

static void bake_test_exit(void) {
    exit(g_flaky ? 0 : -1);
}

void test_is_flaky(void) {
    g_flaky = true;
}

void test_quarantine(const char *date) {
    const char *quarantine_date = date ? date : "unknown";
    bake_print_status("SKIP", BAKE_COLOR_YELLOW);
    if (g_current_suite && g_current_case) {
        printf(": %s.%s: test was quarantined on %s\n",
            g_current_suite->id, g_current_case->id, quarantine_date);
    } else {
        printf(": test was quarantined on %s\n", quarantine_date);
    }
    exit(BAKE_TEST_QUARANTINED);
}

void test_expect_abort(void) {
    g_expect_abort = true;
}

void test_abort(void) {
    if (g_expect_abort) {
        exit(0);
    }

    bake_set_failure(__FILE__, __LINE__, "unexpected abort");
    bake_test_exit();
}

bool _if_test_assert(bool cond, const char *cond_str, const char *file, int line) {
    if (g_current_suite) {
        g_current_suite->assert_count ++;
    }
    if (!cond) {
        char msg[512];
        snprintf(msg, sizeof(msg), "assert(%s)", cond_str);
        bake_set_failure(file, line, msg);
        return false;
    }
    return true;
}

bool _if_test_int(int64_t v1, int64_t v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (g_current_suite) { g_current_suite->assert_count ++; }
    if (v1 != v2) {
        char msg[512];
        snprintf(msg, sizeof(msg), "%s (%lld) != %s (%lld)", str_v1, (long long)v1, str_v2, (long long)v2);
        bake_set_failure(file, line, msg);
        return false;
    }
    return true;
}

bool _if_test_uint(uint64_t v1, uint64_t v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (g_current_suite) { g_current_suite->assert_count ++; }
    if (v1 != v2) {
        char msg[512];
        snprintf(msg, sizeof(msg), "%s (%llu) != %s (%llu)", str_v1, (unsigned long long)v1, str_v2, (unsigned long long)v2);
        bake_set_failure(file, line, msg);
        return false;
    }
    return true;
}

bool _if_test_bool(bool v1, bool v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (g_current_suite) { g_current_suite->assert_count ++; }
    if (v1 != v2) {
        char msg[512];
        snprintf(msg, sizeof(msg), "%s (%s) != %s (%s)", str_v1, v1 ? "true" : "false", str_v2, v2 ? "true" : "false");
        bake_set_failure(file, line, msg);
        return false;
    }
    return true;
}

bool _if_test_flt(double v1, double v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (g_current_suite) { g_current_suite->assert_count ++; }
    double d = fabs(v1 - v2);
    if (d > 0.000001) {
        char msg[512];
        snprintf(msg, sizeof(msg), "%s (%f) != %s (%f)", str_v1, v1, str_v2, v2);
        bake_set_failure(file, line, msg);
        return false;
    }
    return true;
}

bool _if_test_str(const char *v1, const char *v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (g_current_suite) { g_current_suite->assert_count ++; }
    bool equal = false;
    if (!v1 && !v2) {
        equal = true;
    } else if (v1 && v2 && !strcmp(v1, v2)) {
        equal = true;
    }

    if (!equal) {
        char msg[1024];
        snprintf(msg, sizeof(msg), "%s (%s) != %s (%s)", str_v1, v1 ? v1 : "NULL", str_v2, v2 ? v2 : "NULL");
        bake_set_failure(file, line, msg);
        return false;
    }

    return true;
}

bool _if_test_null(void *v, const char *str_v, const char *file, int line) {
    if (g_current_suite) { g_current_suite->assert_count ++; }
    if (v != NULL) {
        char msg[512];
        snprintf(msg, sizeof(msg), "%s is not NULL", str_v);
        bake_set_failure(file, line, msg);
        return false;
    }
    return true;
}

bool _if_test_not_null(void *v, const char *str_v, const char *file, int line) {
    if (g_current_suite) { g_current_suite->assert_count ++; }
    if (v == NULL) {
        char msg[512];
        snprintf(msg, sizeof(msg), "%s is NULL", str_v);
        bake_set_failure(file, line, msg);
        return false;
    }
    return true;
}

bool _if_test_ptr(const void *v1, const void *v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (g_current_suite) { g_current_suite->assert_count ++; }
    if (v1 != v2) {
        char msg[512];
        snprintf(msg, sizeof(msg), "%s (%p) != %s (%p)", str_v1, v1, str_v2, v2);
        bake_set_failure(file, line, msg);
        return false;
    }
    return true;
}

void _test_assert(bool cond, const char *cond_str, const char *file, int line) {
    if (!_if_test_assert(cond, cond_str, file, line)) { bake_test_exit(); }
}
void _test_int(int64_t v1, int64_t v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (!_if_test_int(v1, v2, str_v1, str_v2, file, line)) { bake_test_exit(); }
}
void _test_uint(uint64_t v1, uint64_t v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (!_if_test_uint(v1, v2, str_v1, str_v2, file, line)) { bake_test_exit(); }
}
void _test_bool(bool v1, bool v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (!_if_test_bool(v1, v2, str_v1, str_v2, file, line)) { bake_test_exit(); }
}
void _test_flt(double v1, double v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (!_if_test_flt(v1, v2, str_v1, str_v2, file, line)) { bake_test_exit(); }
}
void _test_str(const char *v1, const char *v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (!_if_test_str(v1, v2, str_v1, str_v2, file, line)) { bake_test_exit(); }
}
void _test_null(void *v, const char *str_v, const char *file, int line) {
    if (!_if_test_null(v, str_v, file, line)) { bake_test_exit(); }
}
void _test_not_null(void *v, const char *str_v, const char *file, int line) {
    if (!_if_test_not_null(v, str_v, file, line)) { bake_test_exit(); }
}
void _test_ptr(const void *v1, const void *v2, const char *str_v1, const char *str_v2, const char *file, int line) {
    if (!_if_test_ptr(v1, v2, str_v1, str_v2, file, line)) { bake_test_exit(); }
}

static int bake_run_case(bake_test_suite *suite, bake_test_case *tc) {
    g_current_suite = suite;
    g_current_case = tc;
    suite->assert_count = 0;
    g_expect_abort = false;
    g_failed = false;
    g_flaky = false;

    if (suite->setup) {
        suite->setup();
    }

    tc->function();

    if (suite->teardown) {
        suite->teardown();
    }

    if (g_expect_abort) {
        bake_set_failure(__FILE__, __LINE__, "expected abort");
    }

    if (g_failed) {
        if (g_flaky) {
            printf("FLAKY %s.%s\n", suite->id, tc->id);
            return 0;
        }
        return -1;
    }

    if (!suite->assert_count) {
        return BAKE_TEST_EMPTY;
    }

    return 0;
}

static const char* bake_lookup_cli_param_only(const char *name) {
    size_t len = strlen(name);
    for (int i = 0; i < g_cli_param_count; i++) {
        const char *p = g_cli_params[i];
        if (!strncmp(p, name, len) && p[len] == '=') {
            return p + len + 1;
        }
    }
    return NULL;
}

static int bake_build_case_command(
    char *cmd,
    size_t cmd_size,
    const char *exec,
    bake_test_suite *suite,
    bake_test_case *tc,
    const int32_t *param_values)
{
    int written = snprintf(cmd, cmd_size, "\"%s\" \"%s.%s\"", exec, suite->id, tc->id);
    if (written < 0 || (size_t)written >= cmd_size) {
        return -1;
    }

    for (int p = 0; p < g_cli_param_count; p++) {
        size_t used = strlen(cmd);
        if ((used + strlen(g_cli_params[p]) + 12) >= cmd_size) {
            break;
        }
        strcat(cmd, " --param ");
        strcat(cmd, g_cli_params[p]);
    }

    for (uint32_t p = 0; p < suite->param_count; p++) {
        bake_test_param *param = &suite->params[p];
        if (bake_lookup_cli_param_only(param->name)) {
            continue;
        }
        int32_t value_cur = param_values ? param_values[p] : param->value_cur;
        if (value_cur < 0 || value_cur >= param->value_count) {
            continue;
        }
        const char *value = param->values[value_cur];
        size_t used = strlen(cmd);
        if ((used + strlen(param->name) + strlen(value) + 16) >= cmd_size) {
            break;
        }
        strcat(cmd, " --param ");
        strcat(cmd, param->name);
        strcat(cmd, "=");
        strcat(cmd, value);
    }

    return 0;
}

typedef struct bake_case_job_t {
    size_t run_index;
    bake_test_case *testcase;
    char cmd[4096];
    char *output;
    size_t output_size;
    int command_rc;
    int test_rc;
    double timeout;
    bool timed_out;
    bake_case_exit_t exit;
    double elapsed;
} bake_case_job_t;

/* The status a case run ends with, as the json report names it. */
static const char* bake_case_status(const bake_case_job_t *job) {
    if (job->command_rc != 0) {
        return "error";
    }
    if (job->timed_out) {
        return "timeout";
    }
    if (job->test_rc == 0) {
        return "pass";
    }
    if (job->test_rc == BAKE_TEST_QUARANTINED) {
        return "quarantined";
    }
    if (job->test_rc == BAKE_TEST_EMPTY) {
        return "empty";
    }
    return job->exit.crashed ? "crash" : "fail";
}

static void bake_write_start_event(
    const char *suite_id,
    const char *param_str,
    const bake_case_job_t *job)
{
    bake_write_event("start", suite_id, job->testcase->id, param_str, NULL, 0, NULL, 0);
}

static void bake_write_end_event(
    const char *suite_id,
    const char *param_str,
    const bake_case_job_t *job)
{
    bake_write_event("end", suite_id, job->testcase->id, param_str,
        bake_case_status(job), job->elapsed, job->output, job->output_size);
}

static FILE* bake_tmpfile(void) {
#if defined(_WIN32)
    return tmpfile();
#else
    const char *dir = getenv("TMPDIR");
    char path[1024];
    snprintf(path, sizeof(path), "%s/bake_test_XXXXXX", dir && dir[0] ? dir : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0) {
        return NULL;
    }
    unlink(path);
    FILE *f = fdopen(fd, "w+");
    if (!f) {
        close(fd);
    }
    return f;
#endif
}

static void bake_case_job_execute(bake_case_job_t *job) {
    double start = bake_time_now();
    FILE *stream = bake_tmpfile();
    if (!stream) {
        job->test_rc = bake_run_subprocess(
            job->cmd, job->timeout, &job->timed_out, &job->exit);
        job->elapsed = bake_time_now() - start;
        return;
    }

    job->test_rc = bake_run_subprocess_to_stream(
        job->cmd, stream, job->timeout, &job->timed_out, &job->exit);
    job->elapsed = bake_time_now() - start;
    fflush(stream);
    if (fseek(stream, 0, SEEK_END) == 0) {
        long end = ftell(stream);
        if (end > 0 && (long)(size_t)end == end) {
            size_t size = (size_t)end;
            job->output = malloc(size);
            if (job->output) {
                rewind(stream);
                job->output_size = fread(job->output, 1, size, stream);
            }
        }
    }
    fclose(stream);
}

static char* bake_case_failure_message(
    const bake_case_job_t *job,
    const char *suite_id,
    const char *case_id)
{
    char prefix[512];
    snprintf(prefix, sizeof(prefix), "FAIL: %s.%s: ", suite_id, case_id);
    size_t prefix_len = strlen(prefix);

    const char *ptr = job->output;
    const char *end = ptr ? ptr + job->output_size : NULL;
    while (ptr && ptr < end) {
        const char *eol = memchr(ptr, '\n', (size_t)(end - ptr));
        if (!eol) {
            eol = end;
        }

        char *line = malloc((size_t)(eol - ptr) + 1);
        if (!line) {
            return NULL;
        }
        size_t len = 0;
        for (const char *p = ptr; p < eol; p++) {
            if (*p == '\033' && (p + 1) < eol && p[1] == '[') {
                p += 2;
                while (p < eol && !((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))) {
                    p++;
                }
                continue;
            }
            if (*p != '\r') {
                line[len ++] = *p;
            }
        }
        line[len] = '\0';

        if (len > prefix_len && !strncmp(line, prefix, prefix_len)) {
            memmove(line, line + prefix_len, len - prefix_len + 1);
            return line;
        }
        free(line);
        ptr = eol + 1;
    }
    return NULL;
}

static void bake_case_crash_describe(char *buf, size_t size, const bake_case_exit_t *exit_info) {
#if defined(_WIN32)
    snprintf(buf, size, "exit code 0x%08llX", (unsigned long long)exit_info->exit_code);
#else
    const char *desc = exit_info->signal ? strsignal(exit_info->signal) : NULL;
    if (exit_info->signal) {
        snprintf(buf, size, "signal %d: %s", exit_info->signal, desc ? desc : "unknown");
    } else {
        snprintf(buf, size, "unknown cause");
    }
#endif
}

static int bake_report_case_job(
    const char *exec,
    bake_test_suite *suite,
    const char *param_str,
    bake_case_job_t *job,
    int *pass,
    int *fail,
    int *empty)
{
    const char *case_id = job->testcase->id;
    bool log_fail = bake_log_fail();
    bool log_skip = bake_log_skip();
    bool job_failed = job->command_rc != 0 || job->timed_out ||
        (job->test_rc != 0 && job->test_rc != BAKE_TEST_QUARANTINED &&
            job->test_rc != BAKE_TEST_EMPTY);
    bool job_skipped = !job_failed && job->test_rc != 0;
    bool log_output = job_failed ? log_fail :
        (job_skipped ? log_skip : bake_log_pass());
    if (job->output_size && log_output) {
        fwrite(job->output, 1, job->output_size, stdout);
    }
    bool ignored = bake_ignored(suite->id, case_id, param_str);
    int rc = ignored ? 0 : -1;
    if (job->command_rc != 0) {
        (*fail) ++;
        bake_record_result(suite->id, case_id, param_str, "error", 0, job->elapsed);
        bake_record_failure(suite->id, case_id, param_str, ignored ? "already failing" : NULL);
        return rc;
    }

    if (job->timed_out) {
        (*fail) ++;
        g_timeout_count ++;
        bake_record_result(suite->id, case_id, param_str, "timeout", 0, job->elapsed);
        bake_record_failure(suite->id, case_id, param_str,
            ignored ? "timeout, already failing" : "timeout");
        if (log_fail) {
            bake_print_status("TIMEOUT", BAKE_COLOR_RED);
            printf(" %s.%s (exceeded %g seconds)\n", suite->id, case_id, job->timeout);
            bake_print_debug_command(exec, suite, job->testcase);
        }
        return rc;
    }

    if (job->test_rc == 0) {
        (*pass) ++;
        bake_record_result(suite->id, case_id, param_str, "pass", 0, job->elapsed);
        return 0;
    }
    if (job->test_rc == BAKE_TEST_QUARANTINED) {
        bake_record_result(suite->id, case_id, param_str, "quarantined", 0, job->elapsed);
        return 0;
    }
    if (job->test_rc == BAKE_TEST_EMPTY) {
        (*empty) ++;
        bake_record_result(suite->id, case_id, param_str, "empty", 0, job->elapsed);
        if (log_skip) {
            bake_print_status("EMPTY", BAKE_COLOR_YELLOW);
            printf(" %s.%s (add test statements)\n", suite->id, case_id);
            bake_print_debug_command(exec, suite, job->testcase);
        }
        return 0;
    }

    (*fail) ++;
    char reason[1024];
    if (job->exit.crashed) {
        char crash[256];
        bake_case_crash_describe(crash, sizeof(crash), &job->exit);
        if (log_fail) {
            bake_print_status("CRASH", BAKE_COLOR_RED);
            printf(" %s.%s (%s)\n", suite->id, case_id, crash);
        }
        snprintf(reason, sizeof(reason), "crash, %s", ignored ? "already failing" : crash);
        bake_record_result(suite->id, case_id, param_str, "crash", job->exit.signal, job->elapsed);
    } else {
        char *message = ignored ? NULL : bake_case_failure_message(job, suite->id, case_id);
        if (ignored) {
            snprintf(reason, sizeof(reason), "already failing");
        } else if (message) {
            snprintf(reason, sizeof(reason), "%s", message);
        } else {
            snprintf(reason, sizeof(reason), "exit code %d", job->test_rc);
        }
        free(message);
        bake_record_result(suite->id, case_id, param_str, "fail", 0, job->elapsed);
    }
    bake_record_failure(suite->id, case_id, param_str, reason);
    if (log_fail) {
        bake_print_debug_command(exec, suite, job->testcase);
    }
    return rc;
}

static int bake_run_suite(const char *test_id, const char *exec, bake_test_suite *suite, int *pass_out, int *fail_out, int *empty_out) {
    int rc = 0;
    int pass = 0;
    int fail = 0;
    int empty = 0;
    char param_str[512] = {0};
    bake_append_suite_params(param_str, sizeof(param_str), suite);

    for (uint32_t i = 0; i < suite->testcase_count && !bake_interrupted(); i++) {
        if (g_trace) {
            bake_print_trace(suite->id, suite->testcases[i].id, param_str);
        }

        bake_case_job_t job = {0};
        job.testcase = &suite->testcases[i];
        job.command_rc = bake_build_case_command(
            job.cmd, sizeof(job.cmd), exec, suite, job.testcase, NULL);
        job.test_rc = -1;
        job.timeout = bake_case_timeout(suite);
        if (job.command_rc == 0) {
            bake_write_start_event(suite->id, param_str, &job);
            bake_case_job_execute(&job);
        }
        bake_write_end_event(suite->id, param_str, &job);
        if (bake_report_case_job(exec, suite, param_str, &job, &pass, &fail, &empty) != 0) {
            rc = -1;
        }
        free(job.output);
    }

    if (bake_suite_report_enabled(fail, empty)) {
        bake_print_report(test_id, suite->id, param_str, pass, fail, empty);
        if (fail || empty) {
            printf("\n");
        }
    }

    if (pass_out) {
        *pass_out += pass;
    }
    if (fail_out) {
        *fail_out += fail;
    }
    if (empty_out) {
        *empty_out += empty;
    }
    return rc;
}

static int bake_run_suite_for_params(const char *test_id, const char *exec, bake_test_suite *suite, uint32_t param, int *pass, int *fail, int *empty) {
    if (!suite->param_count || param >= suite->param_count) {
        return bake_run_suite(test_id, exec, suite, pass, fail, empty);
    }

    int rc = 0;
    bake_test_param *p = &suite->params[param];
    for (int32_t i = 0; i < p->value_count; i++) {
        p->value_cur = i;
        int suite_rc = bake_run_suite_for_params(test_id, exec, suite, param + 1, pass, fail, empty);
        if (suite_rc != 0) {
            rc = -1;
        }
    }
    return rc;
}

typedef struct bake_suite_run_t {
    bake_test_suite *suite;
    int32_t *param_values;
    char param_str[512];
    size_t first_job;
    size_t job_count;
    size_t done_count;
} bake_suite_run_t;

typedef struct bake_case_plan_t {
    bake_suite_run_t *runs;
    size_t run_count;
    size_t run_cap;
    bake_case_job_t *jobs;
    size_t job_count;
    size_t job_cap;
} bake_case_plan_t;

#if defined(_WIN32)
typedef CRITICAL_SECTION bake_jobs_mutex_t;
typedef CONDITION_VARIABLE bake_jobs_cond_t;
typedef HANDLE bake_worker_thread_t;
#else
typedef pthread_mutex_t bake_jobs_mutex_t;
typedef pthread_cond_t bake_jobs_cond_t;
typedef pthread_t bake_worker_thread_t;
#endif

typedef struct bake_case_jobs_t {
    bake_case_plan_t *plan;
    size_t next_job;
    size_t *ready;
    size_t ready_count;
    bake_jobs_mutex_t lock;
    bake_jobs_cond_t done;
} bake_case_jobs_t;

static void bake_jobs_mutex_init(bake_jobs_mutex_t *mutex) {
#if defined(_WIN32)
    InitializeCriticalSection(mutex);
#else
    pthread_mutex_init(mutex, NULL);
#endif
}

static void bake_jobs_mutex_lock(bake_jobs_mutex_t *mutex) {
#if defined(_WIN32)
    EnterCriticalSection(mutex);
#else
    pthread_mutex_lock(mutex);
#endif
}

static void bake_jobs_mutex_unlock(bake_jobs_mutex_t *mutex) {
#if defined(_WIN32)
    LeaveCriticalSection(mutex);
#else
    pthread_mutex_unlock(mutex);
#endif
}

static void bake_jobs_mutex_fini(bake_jobs_mutex_t *mutex) {
#if defined(_WIN32)
    DeleteCriticalSection(mutex);
#else
    pthread_mutex_destroy(mutex);
#endif
}

static void bake_jobs_cond_init(bake_jobs_cond_t *cond) {
#if defined(_WIN32)
    InitializeConditionVariable(cond);
#else
    pthread_cond_init(cond, NULL);
#endif
}

static void bake_jobs_cond_wait(bake_jobs_cond_t *cond, bake_jobs_mutex_t *mutex) {
#if defined(_WIN32)
    SleepConditionVariableCS(cond, mutex, INFINITE);
#else
    pthread_cond_wait(cond, mutex);
#endif
}

static void bake_jobs_cond_broadcast(bake_jobs_cond_t *cond) {
#if defined(_WIN32)
    WakeAllConditionVariable(cond);
#else
    pthread_cond_broadcast(cond);
#endif
}

static void bake_jobs_cond_fini(bake_jobs_cond_t *cond) {
#if defined(_WIN32)
    (void)cond;
#else
    pthread_cond_destroy(cond);
#endif
}

static int bake_parallel_plan_counts(
    bake_test_suite *suites,
    uint32_t suite_count,
    size_t *run_count_out,
    size_t *job_count_out)
{
    size_t run_count = 0;
    size_t job_count = 0;
    size_t size_max = (size_t)-1;

    for (uint32_t s = 0; s < suite_count; s++) {
        bake_test_suite *suite = &suites[s];
        size_t suite_run_count = 1;
        for (uint32_t p = 0; p < suite->param_count; p++) {
            int32_t value_count = suite->params[p].value_count;
            if (value_count <= 0) {
                suite_run_count = 0;
                break;
            }
            if (suite_run_count > size_max / (size_t)value_count) {
                return -1;
            }
            suite_run_count *= (size_t)value_count;
        }

        if (run_count > size_max - suite_run_count) {
            return -1;
        }
        run_count += suite_run_count;

        if (suite->testcase_count &&
            suite_run_count > size_max / (size_t)suite->testcase_count)
        {
            return -1;
        }
        size_t suite_job_count = suite_run_count * (size_t)suite->testcase_count;
        if (job_count > size_max - suite_job_count) {
            return -1;
        }
        job_count += suite_job_count;
    }

    *run_count_out = run_count;
    *job_count_out = job_count;
    return 0;
}

static void bake_parallel_plan_fini(bake_case_plan_t *plan) {
    if (plan->jobs) {
        for (size_t i = 0; i < plan->job_count; i++) {
            free(plan->jobs[i].output);
        }
    }
    if (plan->runs) {
        for (size_t i = 0; i < plan->run_count; i++) {
            free(plan->runs[i].param_values);
        }
    }
    free(plan->runs);
    free(plan->jobs);
    memset(plan, 0, sizeof(*plan));
}

static int bake_parallel_plan_add_run(
    bake_case_plan_t *plan,
    const char *exec,
    bake_test_suite *suite)
{
    if (plan->run_count >= plan->run_cap) {
        return -1;
    }

    bake_suite_run_t *run = &plan->runs[plan->run_count];
    run->suite = suite;
    run->first_job = plan->job_count;
    run->job_count = suite->testcase_count;
    bake_append_suite_params(run->param_str, sizeof(run->param_str), suite);

    if (suite->param_count) {
        if ((size_t)suite->param_count > ((size_t)-1) / sizeof(int32_t)) {
            return -1;
        }
        run->param_values = malloc((size_t)suite->param_count * sizeof(int32_t));
        if (!run->param_values) {
            return -1;
        }
        for (uint32_t p = 0; p < suite->param_count; p++) {
            run->param_values[p] = suite->params[p].value_cur;
        }
    }

    size_t run_index = plan->run_count ++;
    for (uint32_t t = 0; t < suite->testcase_count; t++) {
        if (plan->job_count >= plan->job_cap) {
            return -1;
        }
        bake_case_job_t *job = &plan->jobs[plan->job_count ++];
        job->run_index = run_index;
        job->testcase = &suite->testcases[t];
        job->command_rc = bake_build_case_command(
            job->cmd, sizeof(job->cmd), exec, suite, job->testcase,
            run->param_values);
        job->test_rc = -1;
        job->timeout = bake_case_timeout(suite);
    }

    return 0;
}

static int bake_parallel_plan_add_suite(
    bake_case_plan_t *plan,
    const char *exec,
    bake_test_suite *suite,
    uint32_t param)
{
    if (!suite->param_count || param >= suite->param_count) {
        return bake_parallel_plan_add_run(plan, exec, suite);
    }

    bake_test_param *p = &suite->params[param];
    for (int32_t i = 0; i < p->value_count; i++) {
        p->value_cur = i;
        if (bake_parallel_plan_add_suite(plan, exec, suite, param + 1) != 0) {
            return -1;
        }
    }
    return 0;
}

static int bake_parallel_plan_init(
    bake_case_plan_t *plan,
    const char *exec,
    bake_test_suite *suites,
    uint32_t suite_count)
{
    memset(plan, 0, sizeof(*plan));
    if (bake_parallel_plan_counts(
        suites, suite_count, &plan->run_cap, &plan->job_cap) != 0)
    {
        return -1;
    }

    if (plan->run_cap) {
        plan->runs = calloc(plan->run_cap, sizeof(bake_suite_run_t));
        if (!plan->runs) {
            bake_parallel_plan_fini(plan);
            return -1;
        }
    }
    if (plan->job_cap) {
        plan->jobs = calloc(plan->job_cap, sizeof(bake_case_job_t));
        if (!plan->jobs) {
            bake_parallel_plan_fini(plan);
            return -1;
        }
    }

    for (uint32_t s = 0; s < suite_count; s++) {
        if (bake_parallel_plan_add_suite(plan, exec, &suites[s], 0) != 0) {
            bake_parallel_plan_fini(plan);
            return -1;
        }
    }

    if (plan->run_count != plan->run_cap || plan->job_count != plan->job_cap) {
        bake_parallel_plan_fini(plan);
        return -1;
    }
    return 0;
}

static void bake_case_worker_run(bake_case_jobs_t *jobs) {
    for (;;) {
        bake_jobs_mutex_lock(&jobs->lock);
        size_t job_index = jobs->next_job;
        if (job_index < jobs->plan->job_count) {
            jobs->next_job ++;
        }
        bake_jobs_mutex_unlock(&jobs->lock);

        if (job_index >= jobs->plan->job_count) {
            break;
        }

        bake_case_job_t *job = &jobs->plan->jobs[job_index];
        bake_suite_run_t *run = &jobs->plan->runs[job->run_index];
        bool execute = job->command_rc == 0 && !bake_interrupted();
        if (execute) {
            bake_jobs_mutex_lock(&jobs->lock);
            bake_write_start_event(run->suite->id, run->param_str, job);
            bake_jobs_mutex_unlock(&jobs->lock);
            bake_case_job_execute(job);
        }

        bake_jobs_mutex_lock(&jobs->lock);
        if (execute || job->command_rc != 0) {
            bake_write_end_event(run->suite->id, run->param_str, job);
        }
        run->done_count ++;
        if (run->done_count == run->job_count) {
            jobs->ready[jobs->ready_count ++] = job->run_index;
            bake_jobs_cond_broadcast(&jobs->done);
        }
        bake_jobs_mutex_unlock(&jobs->lock);
    }
}

#if defined(_WIN32)
static DWORD WINAPI bake_case_worker(void *arg) {
    bake_case_worker_run(arg);
    return 0;
}
#else
static void* bake_case_worker(void *arg) {
    bake_case_worker_run(arg);
    return NULL;
}
#endif

static int bake_worker_start(
    bake_worker_thread_t *thread,
    bake_case_jobs_t *jobs)
{
#if defined(_WIN32)
    *thread = CreateThread(NULL, 0, bake_case_worker, jobs, 0, NULL);
    return *thread ? 0 : -1;
#else
    return pthread_create(thread, NULL, bake_case_worker, jobs);
#endif
}

static int bake_worker_join(bake_worker_thread_t thread) {
#if defined(_WIN32)
    DWORD rc = WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    return rc == WAIT_OBJECT_0 ? 0 : -1;
#else
    return pthread_join(thread, NULL);
#endif
}

static void bake_parallel_apply_params(bake_suite_run_t *run) {
    for (uint32_t p = 0; p < run->suite->param_count; p++) {
        run->suite->params[p].value_cur = run->param_values[p];
    }
}

static int bake_parallel_report_run(
    bake_case_plan_t *plan,
    bake_suite_run_t *run,
    const char *test_id,
    const char *exec,
    int *pass_out,
    int *fail_out,
    int *empty_out)
{
    int rc = 0;
    bake_test_suite *suite = run->suite;
    int pass = 0;
    int fail = 0;
    int empty = 0;
    bake_parallel_apply_params(run);

    for (size_t j = 0; j < run->job_count; j++) {
        bake_case_job_t *job = &plan->jobs[run->first_job + j];
        if (g_trace) {
            bake_print_trace(suite->id, job->testcase->id, run->param_str);
        }
        if (bake_report_case_job(exec, suite, run->param_str, job, &pass, &fail, &empty) != 0) {
            rc = -1;
        }
    }

    if (bake_suite_report_enabled(fail, empty)) {
        bake_print_report(test_id, suite->id, run->param_str, pass, fail, empty);
        if (fail || empty) {
            printf("\n");
        }
    }
    fflush(stdout);
    *pass_out += pass;
    *fail_out += fail;
    *empty_out += empty;

    return rc;
}

static int bake_run_cases_parallel(
    const char *test_id,
    const char *exec,
    bake_test_suite *suites,
    uint32_t suite_count,
    int jobs_count,
    int *pass,
    int *fail,
    int *empty)
{
    if (jobs_count < 2) {
        return 1;
    }

    bake_case_plan_t plan;
    if (bake_parallel_plan_init(&plan, exec, suites, suite_count) != 0) {
        return 1;
    }
    if (plan.job_count < 2) {
        bake_parallel_plan_fini(&plan);
        return 1;
    }
    if ((size_t)jobs_count > plan.job_count) {
        jobs_count = (int)plan.job_count;
    }

    bake_case_jobs_t jobs = {
        .plan = &plan,
        .next_job = 0,
        .ready = calloc(plan.run_count, sizeof(size_t)),
        .ready_count = 0
    };
    if (!jobs.ready) {
        bake_parallel_plan_fini(&plan);
        return 1;
    }
    for (size_t r = 0; r < plan.run_count; r++) {
        if (!plan.runs[r].job_count) {
            jobs.ready[jobs.ready_count ++] = r;
        }
    }
    bake_jobs_mutex_init(&jobs.lock);
    bake_jobs_cond_init(&jobs.done);

    bake_worker_thread_t *threads = calloc(
        (size_t)jobs_count, sizeof(bake_worker_thread_t));
    if (!threads) {
        free(jobs.ready);
        bake_jobs_cond_fini(&jobs.done);
        bake_jobs_mutex_fini(&jobs.lock);
        bake_parallel_plan_fini(&plan);
        return 1;
    }

    int started = 0;
    for (int i = 0; i < jobs_count; i++) {
        if (bake_worker_start(&threads[i], &jobs) != 0) {
            break;
        }
        started ++;
    }
    if (!started) {
        free(threads);
        free(jobs.ready);
        bake_jobs_cond_fini(&jobs.done);
        bake_jobs_mutex_fini(&jobs.lock);
        bake_parallel_plan_fini(&plan);
        return 1;
    }

    int rc = 0;
    for (size_t r = 0; r < plan.run_count; r++) {
        bake_jobs_mutex_lock(&jobs.lock);
        while (jobs.ready_count <= r) {
            bake_jobs_cond_wait(&jobs.done, &jobs.lock);
        }
        bake_suite_run_t *run = &plan.runs[jobs.ready[r]];
        bake_jobs_mutex_unlock(&jobs.lock);

        if (bake_interrupted()) {
            continue;
        }
        if (bake_parallel_report_run(
            &plan, run, test_id, exec, pass, fail, empty) != 0)
        {
            rc = -1;
        }
    }

    int join_rc = 0;
    for (int i = 0; i < started; i++) {
        if (bake_worker_join(threads[i]) != 0) {
            join_rc = -1;
        }
    }

    free(threads);
    free(jobs.ready);
    bake_jobs_cond_fini(&jobs.done);
    bake_jobs_mutex_fini(&jobs.lock);
    bake_parallel_plan_fini(&plan);
    if (join_rc != 0) {
        return -1;
    }
    return rc;
}

static void bake_list_tests(bake_test_suite *suites, uint32_t suite_count) {
    for (uint32_t s = 0; s < suite_count; s++) {
        for (uint32_t t = 0; t < suites[s].testcase_count; t++) {
            printf("%s.%s\n", suites[s].id, suites[s].testcases[t].id);
        }
    }
}

static void bake_list_suites(bake_test_suite *suites, uint32_t suite_count) {
    for (uint32_t s = 0; s < suite_count; s++) {
        printf("%s\n", suites[s].id);
    }
}

static void bake_list_commands(const char *exec, bake_test_suite *suites, uint32_t suite_count) {
    for (uint32_t s = 0; s < suite_count; s++) {
        for (uint32_t t = 0; t < suites[s].testcase_count; t++) {
            printf("%s %s.%s\n", exec, suites[s].id, suites[s].testcases[t].id);
        }
    }
}

static bake_test_suite* bake_find_suite(bake_test_suite *suites, uint32_t suite_count, const char *id) {
    for (uint32_t i = 0; i < suite_count; i++) {
        if (!strcmp(suites[i].id, id)) {
            return &suites[i];
        }
    }
    return NULL;
}

static int bake_run_single_test(bake_test_suite *suites, uint32_t suite_count, const char *id) {
    const char *dot = strchr(id, '.');
    if (!dot) {
        return -1;
    }

    char suite_id[256];
    size_t suite_len = (size_t)(dot - id);
    if (suite_len >= sizeof(suite_id)) {
        return -1;
    }
    memcpy(suite_id, id, suite_len);
    suite_id[suite_len] = '\0';

    const char *case_id = dot + 1;
    bake_test_suite *suite = bake_find_suite(suites, suite_count, suite_id);
    if (!suite) {
        printf("test suite '%s' not found\n", suite_id);
        return -1;
    }

    for (uint32_t i = 0; i < suite->testcase_count; i++) {
        if (!strcmp(suite->testcases[i].id, case_id)) {
            return bake_run_case(suite, &suite->testcases[i]);
        }
    }

    printf("testcase '%s' not found\n", id);
    return -1;
}

#ifdef BAKE_TEST_COVERAGE_DIR
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>

void __llvm_profile_set_filename(const char *name);

#define BAKE_TEST_COVERAGE_PATTERN BAKE_TEST_COVERAGE_DIR "/profile-%8m.profraw"

static bool bake_coverage_is_profile(const char *name) {
    size_t len = strlen(name);
    return len > 8 && !strcmp(name + len - 8, ".profraw");
}

static void bake_coverage_init(bool reset) {
    mkdir(BAKE_TEST_COVERAGE_DIR, 0755);

    DIR *dir = reset ? opendir(BAKE_TEST_COVERAGE_DIR) : NULL;
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            if (bake_coverage_is_profile(entry->d_name)) {
                char path[PATH_MAX];
                snprintf(path, sizeof(path), "%s/%s",
                    BAKE_TEST_COVERAGE_DIR, entry->d_name);
                unlink(path);
            }
        }
        closedir(dir);
    }

    setenv("LLVM_PROFILE_FILE", BAKE_TEST_COVERAGE_PATTERN, 1);
    __llvm_profile_set_filename(BAKE_TEST_COVERAGE_PATTERN);
}

#endif

int bake_test_run(const char *test_id, int argc, char *argv[], bake_test_suite *suites, uint32_t suite_count) {
    if (!test_id || !test_id[0]) {
        test_id = "test";
    }

    const char *single_test = NULL;
    const char *suite_filter = NULL;
    int job_count = 1;

    g_cli_param_count = 0;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--list-tests")) {
            bake_list_tests(suites, suite_count);
            return 0;
        }
        if (!strcmp(arg, "--list-suites")) {
            bake_list_suites(suites, suite_count);
            return 0;
        }
        if (!strcmp(arg, "--list-commands")) {
            bake_list_commands(argv[0], suites, suite_count);
            return 0;
        }
        if (!strcmp(arg, "--trace")) {
            g_trace = true;
            continue;
        }
        if (!strcmp(arg, "--param")) {
            if ((i + 1) < argc && strchr(argv[i + 1], '=')) {
                if (g_cli_param_count < BAKE_TEST_PARAM_MAX) {
                    g_cli_params[g_cli_param_count ++] = argv[i + 1];
                }
                i ++;
                continue;
            }
            printf("invalid --param argument\n");
            return -1;
        }
        if (!strcmp(arg, "-j")) {
            if ((i + 1) < argc) {
                int parsed_jobs = atoi(argv[i + 1]);
                if (parsed_jobs > 0) {
                    job_count = parsed_jobs;
                }
                i ++;
                continue;
            }
            printf("missing value for -j\n");
            return -1;
        }
        if (!strcmp(arg, "--timeout")) {
            if ((i + 1) < argc) {
                char *end = NULL;
                double parsed = strtod(argv[i + 1], &end);
                if (end && end != argv[i + 1] && !end[0] && parsed >= 0) {
                    g_cli_timeout = parsed;
                    g_cli_timeout_set = true;
                    i ++;
                    continue;
                }
                printf("invalid value for --timeout\n");
                return -1;
            }
            printf("missing value for --timeout\n");
            return -1;
        }
        if (!strcmp(arg, "--json")) {
            if ((i + 1) < argc) {
                g_json_path = argv[i + 1];
                i ++;
                continue;
            }
            printf("missing value for --json\n");
            return -1;
        }
        if (!strcmp(arg, "--events")) {
            if ((i + 1) < argc) {
#if defined(_WIN32)
                /* Not inherited, so the case processes never hold the stream open */
                g_events = fopen(argv[i + 1], "wN");
#else
                g_events = fopen(argv[i + 1], "w");
#endif
                if (!g_events) {
                    printf("failed to open event stream '%s': %s\n", argv[i + 1], strerror(errno));
                    return -1;
                }
                i ++;
                continue;
            }
            printf("missing value for --events\n");
            return -1;
        }
        if (!strcmp(arg, "--ignore")) {
            if ((i + 1) < argc) {
                g_ignore_path = argv[i + 1];
                i ++;
                continue;
            }
            printf("missing value for --ignore\n");
            return -1;
        }

        if (strchr(arg, '.')) {
            single_test = arg;
        } else {
            suite_filter = arg;
        }
    }

    if (g_ignore_path && bake_ignore_load(g_ignore_path, test_id) != 0) {
        return -1;
    }

    bake_export_colors();

#ifdef BAKE_TEST_COVERAGE_DIR
    bake_coverage_init(!single_test);
#endif

    if (single_test) {
        setvbuf(stdout, NULL, _IONBF, 0);
        return bake_run_single_test(suites, suite_count, single_test);
    }

    printf("HOST: %s %s\n", bake_host_os(), bake_host_arch());
    bake_interrupt_install();

    int pass = 0;
    int fail = 0;
    int empty = 0;
    int rc = 0;
    double start = bake_time_now();

    if (suite_filter) {
        bake_test_suite *suite = bake_find_suite(suites, suite_count, suite_filter);
        if (!suite) {
            printf("test suite '%s' not found\n", suite_filter);
            return -1;
        }
        int parallel_rc = bake_run_cases_parallel(
            test_id, argv[0], suite, 1, job_count,
            &pass, &fail, &empty);
        if (parallel_rc == 1) {
            int suite_rc = bake_run_suite_for_params(
                test_id, argv[0], suite, 0, &pass, &fail, &empty);
            if (suite_rc != 0) {
                rc = -1;
            }
        } else if (parallel_rc != 0) {
            rc = -1;
        }
        bake_interrupt_exit();
        bake_print_failed_tests();
    } else {
        int parallel_rc = bake_run_cases_parallel(
            test_id, argv[0], suites, suite_count, job_count,
            &pass, &fail, &empty);
        if (parallel_rc == 1) {
            for (uint32_t s = 0; s < suite_count; s++) {
                int suite_rc = bake_run_suite_for_params(test_id, argv[0], &suites[s], 0, &pass, &fail, &empty);
                if (suite_rc != 0) {
                    rc = -1;
                }
            }
        } else if (parallel_rc != 0) {
            rc = -1;
        }
        bake_interrupt_exit();
        printf("-----------------------------\n");
        bake_print_report(test_id, "all", "", pass, fail, empty);
        bake_print_failed_tests();
    }

    if (bake_write_json_report(test_id, pass, fail, empty, bake_time_now() - start) != 0) {
        rc = -1;
    }

    return rc;
}
