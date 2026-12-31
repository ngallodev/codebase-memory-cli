/*
 * main.c — Entry point for codebase-memory-cli.
 *
 * Modes:
 *   (default)       Print CLI help
 *   cli <tool> <json>  Run a single tool call and print result
 *   --version       Print version and exit
 *   --help          Print usage and exit
 *   cli --quiet     Show errors only; disable automatic terminal progress
 *   cli --verbose   Include informational logs for one-shot commands
 *   --ui=true/false Enable/disable HTTP UI server (persisted)
 *   --port=N        Set HTTP UI port (persisted, default 9749)
 *
 * Canonical commands execute through neutral operations and the coordination daemon
 * where lifecycle, concurrency, or mutation ownership requires it.
 */
#ifdef _WIN32
/* winsock2 must precede every project header that can transitively include
 * windows.h, otherwise the legacy winsock declarations conflict. */
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include "cbm.h"
#include "store/store.h" // cbm_alloc_init — bind 3rd-party allocators to mimalloc before any sqlite/git init
#include "daemon/application.h"
#include "daemon/bootstrap.h"
#include "daemon/maintenance_monitor.h"
#include "daemon/runtime.h"
#include "daemon/service.h"

#include "daemon/host.h"
#include "daemon/ipc.h"
#include "daemon/project_lock.h"
#include "daemon/version_cohort.h"
#include "foundation/json_args.h"
#include "foundation/json_writer.h"
#include "foundation/mem_core.h"
#include "operations/tool_catalog.h"
#include "operations/test_impact_engine.h"
#include "operations/result_wire.h"
#include "operations/operation.h"
#include "operations/reliability_events.h"
#include "pipeline/pipeline.h"
#include "operations/index_supervisor.h"
#include "cli/cli.h"
#include "cli/runtime_settings.h"
#include "foundation/platform.h"
#include "cli/progress_sink.h"
#include "foundation/constants.h"

#include <stdbool.h>

enum {
    MAIN_MIN_ARGC = 1,
    MAIN_CLI_ARGC = 2,
    MAIN_FLAG_OFF = 5, /* strlen("--ui=") */
    MAIN_PORT_OFF = 7, /* strlen("--port=") */
    MAIN_MAX_PORT = 65536,
    MAIN_PATH_CAP = 4096,
    MAIN_CONNECT_TIMEOUT_MS = 1000,
    /* #2277: the conflict-remedy STATUS probe runs only after a refusal, so it
     * gets the same budget as `daemon status`: the daemon hashes the peer's
     * (~300 MB) image before answering, which can exceed a 1 s connect budget. */
    MAIN_CONFLICT_STATUS_PROBE_TIMEOUT_MS = 3000,
    MAIN_STARTUP_TIMEOUT_MS = 10000,
    /* Backstop for waiting out a held startup transition — see
     * main_local_transition_acquire. Not a budget for healthy contention: a busy
     * lock always resolves, either because the live holder finishes or because
     * the OS finishes reclaiming a dead holder's lock. This only bounds a peer
     * that never finishes, so a command cannot hang indefinitely. */
    MAIN_STARTUP_CONTENTION_CEILING_MS = 120000,
    MAIN_CLIENT_STARTUP_TIMEOUT_MS = 30000,
    MAIN_STARTUP_TIMEOUT_MIN_MS = 1000,
    MAIN_STARTUP_TIMEOUT_MAX_MS = 600000,
    MAIN_REQUEST_TIMEOUT_MS = 24 * 60 * 60 * 1000,
    MAIN_HOOK_CONNECT_TIMEOUT_MS = 250,
    MAIN_HOOK_REQUEST_TIMEOUT_MS = 1500,
    MAIN_HOOK_CLOSE_TIMEOUT_MS = 250,
    MAIN_HOOK_NOTICE_INTERVAL_SECONDS = 900,
    MAIN_CLOSE_TIMEOUT_MS = 5000,
    MAIN_COORDINATION_CLEANUP_MS = 500,
    /* The watchdog only polls, so the STACK it needs is tiny — but on glibc the
     * thread's static TLS block is carved out of this same allocation, and this
     * image's TLS is ~50 KB. At the old 64 KB the request was almost entirely
     * TLS, and when TLS grew past it the thread stopped being creatable at all:
     * the worker then refused to index without containment and SIGKILLed its own
     * group, reported everywhere as a bare "killed (signal 9)" (PR #2233).
     * Sized to hold the TLS block AND a real stack; tests/
     * test_thread_stack_tls_contract.sh keeps the two from converging again. */
    PARENT_WATCHDOG_STACK_SIZE = 256 * CBM_SZ_1K,
};

/* Daemon startup budget, overridable for loaded hosts: a fixed 30 s races
 * whatever else the machine is doing (parallel test waves, CI legs), and a
 * cold daemon on a starved host loses through no fault of its own.
 * CBM_STARTUP_TIMEOUT_MS, clamped to [1s, 10min]; malformed -> default. */
static uint32_t main_startup_timeout_ms(void) {
    const char *raw = cbm_runtime_getenv("CBM_STARTUP_TIMEOUT_MS");
    if (!raw || !raw[0])
        return MAIN_CLIENT_STARTUP_TIMEOUT_MS;
    char *end = NULL;
    long value = strtol(raw, &end, 10);
    if (!end || *end != '\0' || value <= 0)
        return MAIN_CLIENT_STARTUP_TIMEOUT_MS;
    if (value < MAIN_STARTUP_TIMEOUT_MIN_MS)
        return MAIN_STARTUP_TIMEOUT_MIN_MS;
    if (value > MAIN_STARTUP_TIMEOUT_MAX_MS)
        return MAIN_STARTUP_TIMEOUT_MAX_MS;
    return (uint32_t)value;
}
#define SLEN(s) (sizeof(s) - 1)
#include "foundation/log.h"
#include "foundation/diagnostics.h"
#include "foundation/platform.h"
#include "foundation/workspace.h"
#include "foundation/str_util.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/compat_thread.h"
#include "foundation/mem.h"
#include "foundation/mem_events.h"
#include "foundation/profile.h"
#include "foundation/sha256.h"
#include "foundation/secure_random.h"
#include "foundation/win_utf8.h" /* cbm_wide_to_utf8 — Windows UTF-8 argv (#423/#20); no-op on POSIX */
#ifdef _WIN32
#include <shellapi.h> /* CommandLineToArgvW — not pulled in by windows.h under WIN32_LEAN_AND_MEAN */
#include <io.h>
#endif
#include "ui/http_server.h"
#include "ui/embedded_assets.h"
#include "ui/config.h"
#include <yyjson/yyjson.h>

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdatomic.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifndef CBM_VERSION
#define CBM_VERSION "dev"
#endif

/* ── Globals for signal handling ────────────────────────────────── */

static atomic_int g_shutdown = 0;
static cbm_daemon_runtime_client_t *g_daemon_client = NULL;

static uint64_t main_deadline_after(uint32_t timeout_ms);
static int main_run_doctor(int argc, char **argv);

static bool main_session_context(const char *preferred_root, char root_out[MAIN_PATH_CAP],
                                 char allowed_out[MAIN_PATH_CAP], const char **allowed_out_ptr);

typedef struct main_local_cli_lease main_local_cli_lease_t;

struct main_local_cli_lease {
    char *project;
    cbm_project_lock_lease_t *lease;
    main_local_cli_lease_t *next;
};

typedef struct {
    cbm_project_lock_manager_t *manager;
    main_local_cli_lease_t *leases;
    FILE *feedback;
    bool index_worker;
    bool waiting_reported;
} main_local_cli_mutation_t;

typedef struct {
    cbm_mutex_t mutex;
    atomic_int *cancel_flag;
    bool maintenance_cancelled;
} main_local_maintenance_context_t;

static void main_local_maintenance_context_init(main_local_maintenance_context_t *context) {
    memset(context, 0, sizeof(*context));
    cbm_mutex_init(&context->mutex);
}

static void main_local_maintenance_context_destroy(main_local_maintenance_context_t *context) {
    cbm_mutex_destroy(&context->mutex);
    memset(context, 0, sizeof(*context));
}

static void main_local_maintenance_cancel_bind(main_local_maintenance_context_t *context,
                                               atomic_int *cancel_flag) {
    if (!context) {
        return;
    }
    cbm_mutex_lock(&context->mutex);
    context->cancel_flag = cancel_flag;
    cbm_mutex_unlock(&context->mutex);
}

static bool main_local_command_cancel(void *opaque) {
    main_local_maintenance_context_t *context = opaque;
    if (!context) {
        return false;
    }
    cbm_mutex_lock(&context->mutex);
    bool cancelled = context->cancel_flag != NULL;
    if (context->cancel_flag) {
        atomic_store_explicit(context->cancel_flag, 1, memory_order_release);
    }
    context->maintenance_cancelled = context->maintenance_cancelled || cancelled;
    cbm_mutex_unlock(&context->mutex);
    return cancelled;
}

static bool main_local_maintenance_was_cancelled(main_local_maintenance_context_t *context) {
    if (!context) {
        return false;
    }
    cbm_mutex_lock(&context->mutex);
    bool cancelled = context->maintenance_cancelled;
    cbm_mutex_unlock(&context->mutex);
    return cancelled;
}

static void main_local_maintenance_finish(cbm_daemon_maintenance_monitor_t **monitor,
                                          main_local_maintenance_context_t *context,
                                          bool context_initialized, const char *participant) {
    if (monitor && *monitor && !cbm_daemon_maintenance_monitor_stop(monitor)) {
        /* The observer still borrows context (and may be inside cancellation).
         * Freeing command/server/manager memory would be a cross-thread UAF. */
        cbm_log_error("participant.maintenance_join_failed", "participant", participant, "action",
                      "process_exit");
        (void)fflush(stdout);
        (void)fflush(stderr);
        _Exit(EXIT_FAILURE);
    }
    if (context_initialized) {
        main_local_maintenance_context_destroy(context);
    }
}

static _Noreturn void main_coordination_cleanup_fail_stop(const char *component) {
    cbm_log_error("coordination.cleanup_timeout", "component", component, "action", "process_exit");
    (void)fprintf(stderr,
                  "codebase-memory-cli: coordination cleanup timed out (%s); "
                  "terminating so the OS releases retained claims\n",
                  component ? component : "unknown");
    (void)fflush(stdout);
    (void)fflush(stderr);
    _Exit(EXIT_FAILURE);
}

static void main_project_lock_release_fully(cbm_project_lock_lease_t **lease) {
    uint64_t deadline = main_deadline_after(MAIN_COORDINATION_CLEANUP_MS);
    while (lease && *lease) {
        (void)cbm_project_lock_lease_release(lease);
        if (!*lease) {
            return;
        }
        if (cbm_now_ms() >= deadline) {
            main_coordination_cleanup_fail_stop("project_lock_cleanup");
        }
        cbm_usleep(1000);
    }
}

/* Test-only ownership proof consumed by the POSIX worker-lease contract tests.
 * The environment variable is otherwise inert, and only a supervised physical
 * worker may publish it. Publication occurs after the native project lease is
 * acquired, so a marker from the worker also proves that its polling supervisor
 * did not retain the same exclusive lease.
 *
 * COMPILED OUT of ordinary builds alongside the watchdog probe above. This one
 * is benign in isolation (an O_EXCL|O_NOFOLLOW PID file), but it is still
 * test-only code reachable through a caller-supplied path in a shipped binary,
 * and its consumers all build with TEST_SEAMS=1. The crash/hang injectors in
 * internal/cbm/cbm.c are governed by the same boundary. The narrowly validated
 * Windows PATH smoke redirect remains in release artifacts so artifact tests
 * never mutate the runner's live user PATH. */
#ifdef CBM_ENABLE_TEST_SEAMS
static bool main_test_worker_project_lock_marker(const main_local_cli_mutation_t *mutation) {
#ifdef _WIN32
    (void)mutation;
    return true;
#else
    if (!mutation || !mutation->index_worker) {
        return true;
    }
    char marker_path[MAIN_PATH_CAP] = {0};
    if (!cbm_safe_getenv("CBM_TEST_WORKER_PROJECT_LOCK_PID_FILE", marker_path, sizeof(marker_path),
                         NULL) ||
        !marker_path[0]) {
        return true;
    }
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int marker = open(marker_path, flags, 0600);
    if (marker < 0) {
        return false;
    }
    char identity[96];
    int length = snprintf(identity, sizeof(identity), "%ld %ld\n", (long)getpid(), (long)getpgrp());
    bool written = length > 0 && length < (int)sizeof(identity) &&
                   write(marker, identity, (size_t)length) == (ssize_t)length;
    return close(marker) == 0 && written;
#endif
}
#endif

static bool main_local_cli_mutation_begin_internal(void *context, const char *project, bool wait) {
    main_local_cli_mutation_t *mutation = context;
    if (!mutation || !mutation->manager || !project || !project[0]) {
        return false;
    }
    for (;;) {
        cbm_project_lock_lease_t *lease = NULL;
        cbm_private_file_lock_status_t status;
        if (wait) {
            uint64_t now = cbm_now_ms();
            uint64_t deadline = now > UINT64_MAX - 100U ? UINT64_MAX : now + 100U;
            status = cbm_project_lock_acquire(mutation->manager, project, deadline, NULL, &lease);
        } else {
            status = cbm_project_lock_try_acquire(mutation->manager, project, &lease);
        }
        if (status == CBM_PRIVATE_FILE_LOCK_OK && lease) {
            main_local_cli_lease_t *held = calloc(1, sizeof(*held));
            if (held) {
                held->project = cbm_strdup(project);
            }
            if (!held || !held->project) {
                free(held);
                main_project_lock_release_fully(&lease);
                return false;
            }
            held->lease = lease;
            held->next = mutation->leases;
            mutation->leases = held;
#ifdef CBM_ENABLE_TEST_SEAMS
            if (!main_test_worker_project_lock_marker(mutation)) {
                mutation->leases = held->next;
                main_project_lock_release_fully(&held->lease);
                free(held->project);
                free(held);
                return false;
            }
#endif
            return true;
        }
        main_project_lock_release_fully(&lease);
        if (status != CBM_PRIVATE_FILE_LOCK_BUSY) {
            cbm_log_error("cli.project_lock_failed", "project", project, "action",
                          "refuse_mutation");
            return false;
        }
        if (!wait) {
            return false;
        }
        if (mutation->feedback && !mutation->waiting_reported) {
            (void)fprintf(mutation->feedback, "Waiting for another CBM mutation of %s...\n",
                          project);
            (void)fflush(mutation->feedback);
            mutation->waiting_reported = true;
        }
    }
}

static bool main_local_cli_mutation_begin(void *context, const char *project) {
    return main_local_cli_mutation_begin_internal(context, project, true);
}

static bool main_local_cli_mutation_try_begin(void *context, const char *project) {
    return main_local_cli_mutation_begin_internal(context, project, false);
}

static void main_local_cli_mutation_end(void *context, const char *project) {
    main_local_cli_mutation_t *mutation = context;
    if (!mutation || !project) {
        return;
    }
    main_local_cli_lease_t **cursor = &mutation->leases;
    while (*cursor && strcmp((*cursor)->project, project) != 0) {
        cursor = &(*cursor)->next;
    }
    main_local_cli_lease_t *held = *cursor;
    if (held) {
        *cursor = held->next;
        main_project_lock_release_fully(&held->lease);
        free(held->project);
        free(held);
    }
}

static void main_local_cli_mutation_release_all(main_local_cli_mutation_t *mutation) {
    while (mutation && mutation->leases) {
        main_local_cli_lease_t *held = mutation->leases;
        mutation->leases = held->next;
        main_project_lock_release_fully(&held->lease);
        free(held->project);
        free(held);
    }
}

/* Signal handlers only publish intent and close stdin. The daemon host observes
 * the atomic; a connected client unblocks its reader and closes its authenticated
 * daemon connection from normal thread context. */
static void request_shutdown(void) {
    if (atomic_exchange(&g_shutdown, 1)) {
        return; /* already shutting down */
    }
#ifdef _WIN32
    (void)_close(_fileno(stdin));
#else
    (void)close(STDIN_FILENO);
#endif
}

static void signal_handler(int sig) {
    (void)sig;
    request_shutdown();
}

/* ── Parent-process watchdog ────────────────────────────────────── */
/* parent-death watchdog — distilled from #407 (fixes #406, thanks @nvt-pankajsharma).
 *
 * When a supervised worker is launched by a coordinator that later dies without a
 * clean shutdown, the orphaned worker would
 * otherwise linger forever blocked on stdin. POSIX has no portable "notify on
 * parent death" primitive (PR_SET_PDEATHSIG is Linux-only), so we poll getppid:
 * once the parent dies the process is reparented (ppid changes, typically to 1)
 * and we shut down. Windows is unaffected (job objects handle this) — #ifndef. */

#ifndef _WIN32
typedef struct {
    pid_t initial_ppid;
    bool kill_worker_group;
    bool exit_on_parent_death;
} parent_watchdog_config_t;

static void *parent_watchdog_thread(void *arg) {
    parent_watchdog_config_t config = *(parent_watchdog_config_t *)arg;
    const unsigned int poll_interval_us = 500000; /* 500ms */

    while (!atomic_load(&g_shutdown)) {
        cbm_usleep(poll_interval_us);
        if (atomic_load(&g_shutdown)) {
            break;
        }
        /* initial_ppid > 1 guards against an already-orphaned start (ppid==1),
         * where a changing ppid carries no signal. */
        if (config.initial_ppid > 1 && getppid() != config.initial_ppid) {
            static const char msg[] = "level=warn msg=parent.exited reason=ppid_changed\n";
            (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
            if (config.kill_worker_group) {
                /* Valid workers establish pgid == pid before any stateful work.
                 * SIGKILL is deliberate: no non-escaped descendant may continue
                 * after the owning daemon disappears. */
                (void)kill(-getpid(), SIGKILL);
            }
            if (config.exit_on_parent_death) {
                /* Kernel EOF on every inherited daemon socket is the most
                 * reliable cancellation signal when an agent disappears. */
                _exit(0);
            }
            request_shutdown();
            break;
        }
    }
    return NULL;
}

static bool worker_prepare_process_group(void) {
    pid_t process_id = getpid();
    return (setpgid(0, 0) == 0 || getpgrp() == process_id) && getpgrp() == process_id;
}

/* A worker that cannot contain its own process tree must not index: on failure
 * it would keep running as an orphan with no supervisor able to reap it. Shared
 * by the ordered containment steps in the worker path so all of them fail
 * identically — write() and _exit() rather than fprintf/exit, because this runs
 * after fork-sensitive setup and must not touch stdio locks or atexit handlers.
 */
static void worker_containment_unavailable(const char *why) {
    /* WHICH of the containment conditions failed, and the pids behind it. The
     * bare sentence cost a full CI cycle and two emulated builds to attribute
     * (PR #2233): every venue reported the same line, and the supervisor only
     * ever sees `killed (signal 9)` because the refusal SIGKILLs its own group.
     * snprintf into a local buffer touches no stdio lock and no atexit handler,
     * so the fork-sensitivity contract above still holds. */
    char message[256];
    int n = snprintf(message, sizeof(message),
                     "CBM index worker could not start: process-tree containment unavailable "
                     "(%s; pid=%ld pgrp=%ld ppid=%ld)\n",
                     why ? why : "unspecified", (long)getpid(), (long)getpgrp(), (long)getppid());
    if (n > 0) {
        (void)write(STDERR_FILENO, message,
                    (size_t)n < sizeof(message) ? (size_t)n : sizeof(message) - 1);
    }
    (void)kill(-getpid(), SIGKILL);
    _exit(EXIT_FAILURE);
}

/* Test-only crash-orphan probe used by tests/test_worker_watchdog.sh. It is
 * created before the watchdog thread so fork never occurs in a multithreaded
 * worker, and inherits the worker's isolated process group.
 *
 * COMPILED OUT of ordinary builds (see TEST_SEAMS in Makefile.cbm). "Fork a
 * child that ignores SIGTERM and loops forever, then write its PID to a path
 * the caller chose" is a fine test probe and an appalling thing to find in a
 * shipped executable — it is precisely the shape a generic malware classifier
 * is built to notice, and it has no production caller. Seams are OPT-IN so the
 * failure mode of forgetting the flag is a clean binary, not a leaky one; the
 * suites that need it build with TEST_SEAMS=1, and
 * scripts/ci/check-binary-composition.sh fails the release if the marker
 * string ever reappears in an artifact. */
#ifdef CBM_ENABLE_TEST_SEAMS
static bool worker_start_watchdog_test_descendant(void) {
    char pid_path[CBM_SZ_4K] = {0};
    if (!cbm_safe_getenv("CBM_TEST_WORKER_DESCENDANT_PID_FILE", pid_path, sizeof(pid_path), NULL) ||
        !pid_path[0]) {
        return true;
    }
    pid_t descendant = fork();
    if (descendant < 0) {
        return false;
    }
    if (descendant == 0) {
        (void)signal(SIGTERM, SIG_IGN);
        for (;;) {
            cbm_usleep(100000);
        }
    }
    int open_flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_NOFOLLOW
    open_flags |= O_NOFOLLOW;
#endif
    int pid_file = open(pid_path, open_flags, 0600);
    if (pid_file < 0) {
        (void)kill(descendant, SIGKILL);
        (void)waitpid(descendant, NULL, 0);
        return false;
    }
    char pid_text[32];
    int pid_length = snprintf(pid_text, sizeof(pid_text), "%ld\n", (long)descendant);
    bool written = pid_length > 0 && pid_length < (int)sizeof(pid_text) &&
                   write(pid_file, pid_text, (size_t)pid_length) == (ssize_t)pid_length;
    written = close(pid_file) == 0 && written;
    if (!written) {
        (void)unlink(pid_path);
        (void)kill(descendant, SIGKILL);
        (void)waitpid(descendant, NULL, 0);
    }
    return written;
}
#endif

static bool worker_start_parent_watchdog(pid_t initial_ppid) {
    static parent_watchdog_config_t worker_config;
    worker_config.initial_ppid = initial_ppid;
    worker_config.kill_worker_group = true;
    worker_config.exit_on_parent_death = true;
    cbm_thread_t worker_watchdog_tid;
    if (cbm_thread_create(&worker_watchdog_tid, PARENT_WATCHDOG_STACK_SIZE, parent_watchdog_thread,
                          &worker_config) != 0) {
        return false;
    }
    return cbm_thread_detach(&worker_watchdog_tid) == 0;
}

#endif

/* ── CLI mode ───────────────────────────────────────────────────── */

typedef struct {
    const char *command;
    const char *tool_name;
    const char *positional_flag;
    const char *positional_metavar;
    const char *summary;
} cbm_cli_command_alias_t;

static const cbm_cli_command_alias_t CLI_COMMAND_ALIASES[] = {
    {"index", "index_repository", "--repo-path", "PATH", "Index a repository"},
    {"status", "index_status", NULL, NULL, "Show index status"},
    {"search", "search_graph", "--query", "QUERY", "Search the code graph"},
    {"trace", "trace_path", "--function-name", "SYMBOL", "Trace callers and callees"},
    {"snippet", "get_code_snippet", "--qualified-name", "SYMBOL", "Read source for a symbol"},
    {"coverage", "check_index_coverage", "--paths", "PATH", "Check index coverage for a path"},
    {"projects", "list_projects", NULL, NULL, "List indexed projects"},
    {"schema", "get_graph_schema", NULL, NULL, "Describe graph labels and relationships"},
    {"query", "query_graph", "--query", "QUERY", "Run a graph query"},
    {"architecture", "get_architecture", NULL, NULL, "Describe indexed architecture"},
    {"changes", "detect_changes", NULL, NULL, "Show changed files and impact"},
    {"source-search", "search_code", "--pattern", "PATTERN",
     "Search source text with graph context"},
    {"outline", "get_file_outline", "--file-path", "PATH", "List indexed symbols in a source file"},
    {"delete-project", "delete_project", "--project", "PROJECT", "Delete an indexed project"},
    {"manage-adr", "manage_adr", NULL, NULL, "Read and update the project ADR"},
    {"compare", "compare_graphs", NULL, NULL, "Compare two indexed project snapshots"},
    {"ingest-traces", "ingest_traces", NULL, NULL, "Accept runtime trace observations"},
};

static const cbm_cli_command_alias_t *cli_command_alias_find(const char *command) {
    if (!command) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(CLI_COMMAND_ALIASES) / sizeof(CLI_COMMAND_ALIASES[0]); i++) {
        if (strcmp(command, CLI_COMMAND_ALIASES[i].command) == 0) {
            return &CLI_COMMAND_ALIASES[i];
        }
    }
    return NULL;
}

#define CLI_USAGE CBM_CLI_USAGE /* `cli --help`; wording lives in cli.h (#2102) */

/* Strip a flag from argv, returning true if found. */
static bool cli_strip_flag(int *argc, char **argv, const char *flag) {
    for (int i = 0; i < *argc; i++) {
        if (strcmp(argv[i], flag) != 0) {
            continue;
        }
        for (int j = i; j < *argc - SKIP_ONE; j++) {
            argv[j] = argv[j + SKIP_ONE];
        }
        (*argc)--;
        return true;
    }
    return false;
}

/* Strip a flag AND its following value from argv, returning the value (a pointer
 * into the original argv strings, valid for the process lifetime) or NULL if the
 * flag is absent. */
static const char *cli_strip_flag_value(int *argc, char **argv, const char *flag) {
    for (int i = 0; i < *argc; i++) {
        if (strcmp(argv[i], flag) != 0) {
            continue;
        }
        const char *value = (i + SKIP_ONE < *argc) ? argv[i + SKIP_ONE] : NULL;
        int remove_count = value ? 2 : 1;
        for (int j = i; j < *argc - remove_count; j++) {
            argv[j] = argv[j + remove_count];
        }
        *argc -= remove_count;
        return value;
    }
    return NULL;
}

/* Portable "is fd a terminal?" — _isatty on Windows, isatty on POSIX. */
#ifdef _WIN32
#define cli_isatty(fd) _isatty(fd)
#else
#define cli_isatty(fd) isatty(fd)
#endif

enum { CLI_SLURP_CHUNK = 4096 };

/* Read an open stream fully into a heap, NUL-terminated string. Caller frees.
 * Returns NULL on allocation failure. Reads binary-clean (UTF-8 JSON, no shell
 * quoting needed). */
static char *cli_slurp_stream(FILE *f) {
    size_t cap = CLI_SLURP_CHUNK;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        return NULL;
    }
    char tmp[CLI_SLURP_CHUNK];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0) {
        if (len + n + 1 > cap) {
            while (len + n + 1 > cap) {
                cap *= 2;
            }
            char *nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
        }
        memcpy(buf + len, tmp, n);
        len += n;
    }
    buf[len] = '\0';
    return buf;
}

/* Slurp a file path into a heap, NUL-terminated string. Caller frees. */
static char *cli_slurp_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    char *s = cli_slurp_stream(f);
    (void)fclose(f);
    return s;
}

/* True if the first non-whitespace byte of s is '{' (raw-JSON detection). */
static bool cli_first_nonspace_is_brace(const char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') {
        s++;
    }
    return *s == '{';
}

static char *main_local_cli_daemon_execute(const char *tool_name, const char *args_json,
                                           bool *is_error_out, bool quiet_requested);

/* Slice 1 product boundary: canonical read-only CLI commands execute in the
 * already-coordinated one-shot process instead of opening another daemon-backed
 * session. This removes persistent-session/watch lifecycle from ordinary CLI
 * reads while the historical dispatcher is extracted into a protocol-neutral
 * operation layer in Slice 2. Indexing deliberately remains daemon-side so its
 * supervised worker, memory budget, process containment, and mutation leases
 * stay intact. */
static bool main_canonical_cli_tool_is_local_read(const char *tool_name) {
    const cbm_operation_descriptor_t *operation = cbm_operation_find(tool_name);
    return operation && operation->read_only;
}

static bool main_invocation_is_local_read(int argc, char **argv) {
    /* Only named commands dispatch registry reads in-process. */
    int command = SKIP_ONE;
    while (command < argc && strcmp(argv[command], "--profile") == 0) {
        command++;
    }
    const cbm_cli_command_alias_t *alias =
        command < argc ? cli_command_alias_find(argv[command]) : NULL;
    return alias && main_canonical_cli_tool_is_local_read(alias->tool_name);
}

static bool main_canonical_cli_tool_needs_project(const char *tool_name) {
    const cbm_operation_descriptor_t *operation = cbm_operation_find(tool_name);
    return operation && operation->requires_project;
}

/* Canonical CLI commands are repository-oriented: when a project argument is
 * omitted, bind the command to the project deterministically derived from the
 * current repository root. Explicit project selectors always win. The daemon
 * protocol historically expected callers to repeat this field on every tool
 * invocation; that is unnecessary friction for a shell-native interface. */
static char *main_canonical_cli_args_with_project(const char *tool_name, const char *args_json,
                                                  const char *default_project) {
    if (!main_canonical_cli_tool_needs_project(tool_name) || !args_json || !default_project ||
        !default_project[0]) {
        return NULL;
    }
    yyjson_doc *doc = yyjson_read(args_json, strlen(args_json), 0);
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    if (!yyjson_is_obj(root)) {
        if (doc) {
            yyjson_doc_free(doc);
        }
        return NULL;
    }
    static const char *const project_keys[] = {
        "project",
        "project_name",
        "project_id",
        "projectName",
    };
    for (size_t i = 0; i < sizeof(project_keys) / sizeof(project_keys[0]); i++) {
        if (yyjson_obj_get(root, project_keys[i])) {
            yyjson_doc_free(doc);
            return NULL;
        }
    }
    const char *cache_dir = cbm_resolve_cache_dir();
    if (!cache_dir || !cbm_validate_project_name(default_project)) {
        return NULL;
    }
    char db_path[MAIN_PATH_CAP];
    int db_len = snprintf(db_path, sizeof(db_path), "%s/%s.db", cache_dir, default_project);
    if (db_len <= 0 || (size_t)db_len >= sizeof(db_path)) {
        return NULL;
    }
    cbm_store_t *store = cbm_store_open_path_query(db_path);
    if (!store) {
        return NULL;
    }
    cbm_project_t indexed = {0};
    bool indexed_ok = cbm_store_get_project(store, default_project, &indexed) == CBM_STORE_OK;
    cbm_project_free_fields(&indexed);
    cbm_store_close(store);
    if (!indexed_ok) {
        return NULL;
    }
    const char *project = default_project;
    yyjson_mut_doc *mut = yyjson_doc_mut_copy(doc, NULL);
    yyjson_doc_free(doc);
    if (!mut) {
        return NULL;
    }
    yyjson_mut_val *mut_root = yyjson_mut_doc_get_root(mut);
    if (!yyjson_mut_obj_add_strcpy(mut, mut_root, "project", project)) {
        yyjson_mut_doc_free(mut);
        return NULL;
    }
    char *encoded = yyjson_mut_write(mut, 0, NULL);
    yyjson_mut_doc_free(mut);
    return encoded;
}

/* A supervised worker runs in the DAEMON's environment, not the requesting
 * client's. The daemon admitted this request under the client's session policy
 * and re-executed us with the canonical repo_path in the args (both daemon
 * spawn paths rewrite it), so the request itself is the worker's workspace
 * scope: repository == session root == allowed root. Without this, a fresh
 * worker fell back to the process-wide CBM_ALLOWED_ROOT inherited from whoever
 * started the daemon and refused every admitted session outside it. Returns
 * NULL once scoped, otherwise the reason to fail closed: a worker never indexes
 * under an ambient policy.
 *
 * A repository that cannot be canonicalized (it does not exist) can only have
 * been admitted by a session with no declared boundary, because containment
 * needs a real path. The worker mirrors that with an explicit unrestricted
 * policy - still never the environment fallback - so the pipeline reports the
 * missing repository as the tool error it always was, instead of the
 * supervisor misreading a refused worker as a crash. `scope` backs the runtime's
 * borrowed session_root/allowed_root strings and must outlive the operation. */
static const char *main_index_worker_scope_request(cbm_operation_runtime_t *runtime,
                                                   const char *args_json, char *scope,
                                                   size_t scope_size) {
    yyjson_doc *doc = args_json ? yyjson_read(args_json, strlen(args_json), 0) : NULL;
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    yyjson_val *repo_val = yyjson_is_obj(root) ? yyjson_obj_get(root, "repo_path") : NULL;
    const char *repo_path = yyjson_is_str(repo_val) ? yyjson_get_str(repo_val) : NULL;
    if (!repo_path || !repo_path[0]) {
        if (doc) {
            yyjson_doc_free(doc);
        }
        return "request names no repo_path";
    }
    char canonical[MAIN_PATH_CAP];
    bool exists = cbm_canonical_path(repo_path, canonical, sizeof(canonical)) != 0;
    const char *chosen = exists ? canonical : repo_path;
    bool fits = strlen(chosen) < scope_size;
    if (fits) {
        memcpy(scope, chosen, strlen(chosen) + 1U);
    }
    yyjson_doc_free(doc);
    if (!fits) {
        return "session context could not be installed";
    }
    runtime->session_root = scope;
    runtime->allowed_root = exists ? scope : NULL;
    runtime->allowed_root_policy_set = true;
    return NULL;
}

static int run_cli(int argc, char **argv, cbm_project_lock_manager_t *project_locks,
                   main_local_maintenance_context_t *maintenance_context, bool canonical_mode) {
    cbm_cli_output_flags_t output_flags;
    char output_error[CBM_SZ_512] = {0};
    if (!cbm_cli_output_flags_parse(&argc, argv, &output_flags, output_error,
                                    sizeof(output_error))) {
        (void)fprintf(stderr, "error: %s\n",
                      output_error[0] ? output_error : "invalid output mode");
        (void)fprintf(stderr, CLI_USAGE);
        return SKIP_ONE;
    }
    cbm_cli_diagnostics_configure(output_flags.quiet_requested, output_flags.verbose_requested);
    if (argc == 1 && argv && (strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0)) {
        (void)fputs(CLI_USAGE, stdout);
        return 0;
    }
    if (argc < MAIN_MIN_ARGC) {
        (void)fprintf(stderr, CLI_USAGE);
        return SKIP_ONE;
    }

    bool json_requested = cli_strip_flag(&argc, argv, "--json");

    /* Supervisor worker role: when this process was spawned as a supervised index
     * worker, run indexing in-process (never re-supervise) and write the result to
     * the given file for the parent to read back. Stripped here so the tool
     * dispatch below sees only the tool name + its args. */
    bool index_worker = cli_strip_flag(&argc, argv, "--index-worker");
    (void)cli_strip_flag_value(&argc, argv, CBM_INDEX_WORKER_BUILD_ARG);
    const char *response_out = cli_strip_flag_value(&argc, argv, "--response-out");
    (void)cli_strip_flag_value(&argc, argv, CBM_INDEX_WORKER_MEMORY_BUDGET_ARG);
    bool worker_single_thread = cli_strip_flag(&argc, argv, CBM_INDEX_WORKER_SINGLE_THREAD_ARG);
    const char *worker_marker = cli_strip_flag_value(&argc, argv, CBM_INDEX_WORKER_MARKER_ARG);
    const char *worker_quarantine =
        cli_strip_flag_value(&argc, argv, CBM_INDEX_WORKER_QUARANTINE_ARG);
    const char *worker_publish_fence =
        cli_strip_flag_value(&argc, argv, CBM_INDEX_WORKER_PUBLISH_FENCE_ARG);
    const char *worker_stage_token =
        cli_strip_flag_value(&argc, argv, CBM_INDEX_WORKER_STAGE_TOKEN_ARG);
    if (index_worker) {
        /* The graph lives on this process's heaps: SQLite gets heaps of its
         * own here, and only here (cbm_sqlite_dedicated_heap). */
        cbm_sqlite_dedicated_heap(true);
        cbm_memev_process_role("worker");
        /* A full index saturates every core; run it below normal priority so
         * interactive CLI/MCP queries are not starved. Before any indexing
         * thread exists, so they all inherit it. Failure is harmless. */
        if (!cbm_lower_cpu_priority()) {
            cbm_log_info("index.worker.priority", "lowered", "false");
        }
    }
    cbm_index_set_worker_role_options(index_worker, response_out, worker_single_thread,
                                      worker_marker, worker_quarantine,
                                      cbm_index_worker_memory_budget_bytes(), worker_stage_token);
    cbm_index_set_worker_publish_fence(index_worker ? worker_publish_fence : NULL);

    if (argc < MAIN_MIN_ARGC) {
        (void)fprintf(stderr, CLI_USAGE);
        return SKIP_ONE;
    }

    const char *tool_name = argv[0];
    int rem_argc = argc - SKIP_ONE; /* args following the tool name */
    char **rem_argv = argv + SKIP_ONE;

    /* --help / -h : print per-tool help (from the tool's input_schema) and exit
     * before any server work. */
    for (int i = 0; i < rem_argc; i++) {
        if (strcmp(rem_argv[i], "--help") == 0 || strcmp(rem_argv[i], "-h") == 0) {
            if (cbm_cli_print_tool_help(tool_name) != 0) {
                (void)fprintf(stderr, "error: unknown tool '%s'\n", tool_name);
                return SKIP_ONE;
            }
            return 0;
        }
    }

    /* Resolve the JSON arguments. Precedence: --args-file, then raw JSON
     * (back-compat), then --flags, then piped stdin, then empty {}. */
    char *heap_args = NULL; /* freed before return when set */
    const char *args_json = "{}";

    int args_file_idx = -1;
    for (int i = 0; i < rem_argc; i++) {
        if (strcmp(rem_argv[i], "--args-file") == 0) {
            args_file_idx = i;
            break;
        }
    }

    if (args_file_idx >= 0) {
        if (args_file_idx + SKIP_ONE >= rem_argc) {
            (void)fprintf(stderr, "error: --args-file requires a path argument\n");
            return SKIP_ONE;
        }
        const char *path = rem_argv[args_file_idx + SKIP_ONE];
        heap_args = cli_slurp_file(path);
        if (!heap_args) {
            (void)fprintf(stderr, "error: cannot read args file '%s'\n", path);
            return SKIP_ONE;
        }
        args_json = heap_args;
    } else if (rem_argc >= SKIP_ONE && cli_first_nonspace_is_brace(rem_argv[0])) {
        /* raw-JSON back-compat: cli <tool> '{"k":"v"}' (deprecated path). Warn on
         * STDERR only — stdout must stay clean JSON for piping. */
        if (!output_flags.quiet_requested) {
            (void)fprintf(stderr,
                          "warning: passing raw JSON to 'cli %s' is deprecated and "
                          "will be removed in a future release; use flags (run 'cli "
                          "%s --help'), --args-file <path>, or piped stdin.\n",
                          tool_name, tool_name);
        }
        args_json = rem_argv[0];
    } else if (rem_argc >= SKIP_ONE && strncmp(rem_argv[0], "--", 2) == 0) {
        /* flag form: cli <tool> --flag value --bare-bool ... */
        char *err = NULL;
        heap_args = cbm_cli_build_args_json(tool_name, rem_argc, rem_argv, &err);
        if (!heap_args) {
            (void)fprintf(stderr, "error: %s\n", err ? err : "invalid arguments");
            free(err);
            return SKIP_ONE;
        }
        args_json = heap_args;
    } else if (!canonical_mode &&
               cbm_cli_args_from_stdin_allowed(tool_name, cbm_cli_stdin_kind(0))) {
        /* Legacy `cli <tool>` retains its piped-JSON channel. Canonical named
         * commands never read stdin implicitly: automation commonly inherits
         * an open pipe with no writer, and a shell-native command such as
         * `projects` or `status` must not block waiting for an EOF that has no
         * semantic meaning. Canonical callers use flags or --args-file. */
        heap_args = cli_slurp_stream(stdin);
        if (heap_args && heap_args[0]) {
            args_json = heap_args;
        } else {
            free(heap_args);
            heap_args = NULL;
            args_json = "{}";
        }
    }

    /* Outer --json keeps canonical automation on the JSON payload surface. */
    const char *schema = cbm_tool_catalog_input_schema(tool_name);
    if (json_requested && schema && strstr(schema, "\"format\"")) {
        yyjson_doc *input = yyjson_read(args_json, strlen(args_json), 0);
        yyjson_mut_doc *doc = input ? yyjson_doc_mut_copy(input, NULL) : NULL;
        if (input)
            yyjson_doc_free(input);
        yyjson_mut_val *root = doc ? yyjson_mut_doc_get_root(doc) : NULL;
        char *encoded = NULL;
        if (yyjson_mut_is_obj(root)) {
            yyjson_mut_obj_remove_key(root, "format");
            if (yyjson_mut_obj_add_str(doc, root, "format", "json"))
                encoded = yyjson_mut_write(doc, 0, NULL);
        }
        if (doc)
            yyjson_mut_doc_free(doc);
        if (!encoded) {
            fprintf(stderr, "error: could not select JSON output\n");
            free(heap_args);
            return SKIP_ONE;
        }
        free(heap_args);
        heap_args = encoded;
        args_json = heap_args;
    }

    bool progress =
        !index_worker && cbm_cli_progress_enabled(output_flags.progress_requested,
                                                  output_flags.quiet_requested, cli_isatty(2) != 0);
    uint64_t progress_started_ms = cbm_now_ms();
    if (progress) {
        cbm_progress_sink_init(stderr);
        cbm_cli_progress_start(stderr, tool_name);
    }

    /* Indexing always executes daemon-side now (the daemon's supervisor
     * spawns and budgets the worker); no local supervision prep remains for
     * one-shot commands. */
    cbm_operation_result_t operation_result = {0};
    bool have_operation_result = false;
    atomic_int local_cancel_flag;
    atomic_init(&local_cancel_flag, 0);
    main_local_cli_mutation_t mutation = {
        .manager = project_locks,
        .feedback = progress ? stderr : NULL,
        .index_worker = index_worker,
    };
    bool maintenance_binding_failed = false;
    bool maintenance_cancelled = false;
    char worker_scope[MAIN_PATH_CAP];
    const char *worker_scope_refused = NULL;
    bool local_canonical_read =
        !index_worker && canonical_mode && main_canonical_cli_tool_is_local_read(tool_name);
    if (local_canonical_read) {
        char session_root[MAIN_PATH_CAP];
        char allowed_root[MAIN_PATH_CAP];
        const char *allowed_root_ptr = NULL;
        char *default_project = NULL;
        if (main_session_context(NULL, session_root, allowed_root, &allowed_root_ptr)) {
            (void)allowed_root_ptr; /* authorization stays enforced by indexed-root admission */
            default_project = cbm_project_name_from_path(session_root);
        }
        char *canonical_args =
            main_canonical_cli_args_with_project(tool_name, args_json, default_project);
        const char *dispatch_args = canonical_args ? canonical_args : args_json;
        const cbm_operation_descriptor_t *operation = cbm_operation_find(tool_name);
        if (operation) {
            cbm_operation_context_t operation_context = {0};
            operation_result =
                cbm_operation_execute(&operation_context, operation->id, dispatch_args);
            have_operation_result = true;
        }
        free(canonical_args);
        free(default_project);
        maintenance_cancelled = main_local_maintenance_was_cancelled(maintenance_context);
    } else if (!index_worker) {
        bool daemon_operation_error = false;
        operation_result.payload = main_local_cli_daemon_execute(
            tool_name, args_json, &daemon_operation_error, output_flags.quiet_requested);
        operation_result.is_error = daemon_operation_error;
        have_operation_result = operation_result.payload != NULL;
    } else {
        const cbm_operation_descriptor_t *operation = cbm_operation_find(tool_name);
        cbm_operation_runtime_t runtime = {0};
        runtime.mutation_begin = main_local_cli_mutation_begin;
        runtime.mutation_try_begin = main_local_cli_mutation_try_begin;
        runtime.mutation_end = main_local_cli_mutation_end;
        runtime.mutation_context = &mutation;
        runtime.cancel_flag = &local_cancel_flag;
        cbm_operation_context_t operation_context = {.runtime = &runtime};
        worker_scope_refused = main_index_worker_scope_request(&runtime, args_json, worker_scope,
                                                               sizeof(worker_scope));
        maintenance_binding_failed = !worker_scope_refused && maintenance_context == NULL;
        if (operation && !worker_scope_refused && maintenance_context) {
            main_local_maintenance_cancel_bind(maintenance_context, &local_cancel_flag);
            operation_result = cbm_operation_execute(&operation_context, operation->id, args_json);
            have_operation_result = true;
            main_local_maintenance_cancel_bind(maintenance_context, NULL);
            maintenance_cancelled = main_local_maintenance_was_cancelled(maintenance_context);
        }
    }
    if (!have_operation_result || !operation_result.payload) {
        if (worker_scope_refused) {
            (void)fprintf(stderr, "error: request workspace scope invalid: %s\n",
                          worker_scope_refused);
        } else if (maintenance_binding_failed) {
            (void)fprintf(stderr,
                          "error: local %s maintenance cancellation could not bind safely\n",
                          index_worker ? "worker" : "CLI");
        } else if (index_worker) {
            (void)fprintf(stderr, "error: failed to run local worker server\n");
        }
        main_local_cli_mutation_release_all(&mutation);
        if (progress) {
            cbm_progress_sink_fini();
            cbm_cli_progress_finish(stderr, tool_name, false, cbm_now_ms() - progress_started_ms);
        }
        free(heap_args);
        return SKIP_ONE;
    }
    int exit_code = 0;

    if (cbm_index_worker_active()) {
        const char *ro = cbm_index_worker_response_out();
        /* Waste dump + execution counts BEFORE the response: the parent may
         * end the worker as soon as the response file is complete, and the
         * fast exit below skips every at-exit writer anyway. */
        cbm_memev_process_exit();
        char *wire = cbm_operation_result_wire_encode(&operation_result);
        bool worker_response_written = false;
        if (ro && wire) {
            FILE *rf = cbm_fopen(ro, "wb");
            if (rf) {
                int write_rc = fputs(wire, rf);
                int close_rc = fclose(rf);
                worker_response_written = write_rc >= 0 && close_rc == 0;
            }
        }
        free(wire);
        cbm_log_info("index.worker.fast_exit", "action", "_Exit");
        fflush(NULL);
        _Exit(worker_response_written ? 0 : SKIP_ONE);
    }
    FILE *stream = operation_result.is_error ? stderr : stdout;
    (void)fprintf(stream, "%s\n", operation_result.payload);
    exit_code = operation_result.is_error ? SKIP_ONE : 0;
    exit_code = cbm_cli_exit_status_after_maintenance(exit_code, maintenance_cancelled);
    cbm_operation_result_dispose(&operation_result);
    main_local_cli_mutation_release_all(&mutation);
    if (progress) {
        cbm_progress_sink_fini();
        cbm_cli_progress_finish(stderr, tool_name, exit_code == 0,
                                cbm_now_ms() - progress_started_ms);
    }
    free(heap_args);
    return exit_code;
}

static int run_named_cli(const cbm_cli_command_alias_t *alias, int argc, char **argv,
                         cbm_project_lock_manager_t *project_locks,
                         main_local_maintenance_context_t *maintenance_context) {
    if (!alias) {
        return SKIP_ONE;
    }
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("%s — %s\n\n", alias->command, alias->summary);
            printf("Usage:\n  codebase-memory-cli %s", alias->command);
            if (alias->positional_metavar) {
                printf(" [%s]", alias->positional_metavar);
            }
            printf(" [options]\n\n");
            printf("Use --project to select the indexed project.\n\n");
            return cbm_cli_print_tool_flags(alias->tool_name) == 0 ? 0 : SKIP_ONE;
        }
    }

    /* Named commands are intentionally thin. The existing schema-driven flag
     * parser remains the single argument contract during Slice 1; positional
     * sugar is translated into that same flag vocabulary before run_cli sees
     * it. Raw JSON remains available only through the legacy `cli <tool>`
     * compatibility form. */
    bool has_positional = argc > 0 && argv && argv[0] && strncmp(argv[0], "--", 2) != 0;
    if (has_positional && !alias->positional_flag) {
        (void)fprintf(stderr,
                      "error: '%s' does not accept a positional argument; run '%s --help'\n",
                      alias->command, alias->command);
        return SKIP_ONE;
    }

    size_t extra = has_positional ? 2U : 0U;
    size_t mapped_count = 1U + (size_t)argc + extra;
    char **mapped = cbm_calloc(CBM_MEM_CLASS_OTHER, (mapped_count + 1U) * sizeof(*mapped));
    if (!mapped) {
        (void)fprintf(stderr, "error: out of memory while preparing '%s'\n", alias->command);
        return SKIP_ONE;
    }
    size_t out = 0;
    char *literal_path = NULL;
    mapped[out++] = (char *)alias->tool_name;
    if (has_positional) {
        if (strcmp(alias->command, "coverage") == 0) {
            /* A positional PATH always names one file, including literal commas. */
            yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *paths = doc ? yyjson_mut_arr(doc) : NULL;
            if (paths && yyjson_mut_arr_add_str(doc, paths, argv[0])) {
                yyjson_mut_doc_set_root(doc, paths);
                literal_path =
                    yyjson_mut_write_opts(doc, 0, cbm_json_writer_allocator(), NULL, NULL);
            }
            yyjson_mut_doc_free(doc);
            if (!literal_path) {
                (void)fprintf(stderr, "error: could not encode coverage path\n");
                cbm_free(CBM_MEM_CLASS_OTHER, mapped);
                return SKIP_ONE;
            }
        }
        mapped[out++] = (char *)alias->positional_flag;
        mapped[out++] = literal_path ? literal_path : argv[0];
        for (int i = 1; i < argc; i++) {
            mapped[out++] = argv[i];
        }
    } else {
        for (int i = 0; i < argc; i++) {
            mapped[out++] = argv[i];
        }
    }
    int result = run_cli((int)out, mapped, project_locks, maintenance_context, true);
    cbm_free(CBM_MEM_CLASS_OTHER, literal_path);
    cbm_free(CBM_MEM_CLASS_OTHER, mapped);
    return result;
}

static bool dispatch_named_help(int argc, char **argv, cbm_project_lock_manager_t *project_locks,
                                main_local_maintenance_context_t *maintenance_context,
                                int *result) {
    if (argc <= SKIP_ONE) {
        return false;
    }
    const cbm_cli_command_alias_t *alias = cli_command_alias_find(argv[SKIP_ONE]);
    if (!alias) {
        return false;
    }
    for (int i = SKIP_ONE + SKIP_ONE; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            cbm_mem_init_with_cap(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram),
                                  cbm_index_worker_memory_budget_bytes());
            *result = run_named_cli(alias, argc - SKIP_ONE - SKIP_ONE, argv + SKIP_ONE + SKIP_ONE,
                                    project_locks, maintenance_context);
            return true;
        }
    }
    return false;
}

/* ── Help ───────────────────────────────────────────────────────── */

static void print_help(void) {
    printf("codebase-memory-cli %s — local code intelligence CLI\n\n", CBM_VERSION);
    printf("Usage:\n");
    printf("  codebase-memory-cli <command> [options]\n\n");
    printf("Core commands:\n");
    for (size_t i = 0; i < sizeof(CLI_COMMAND_ALIASES) / sizeof(CLI_COMMAND_ALIASES[0]); i++) {
        printf("  %-10s %s\n", CLI_COMMAND_ALIASES[i].command, CLI_COMMAND_ALIASES[i].summary);
    }
    printf("\nExamples:\n");
    printf("  codebase-memory-cli index .\n");
    printf("  codebase-memory-cli search ClaimValidator\n");
    printf("  codebase-memory-cli trace ClaimValidator.validate --direction both\n");
    printf("  codebase-memory-cli snippet ClaimValidator.validate\n");
    printf("  codebase-memory-cli coverage src/Claims/ClaimValidator.cs\n");
    printf("  codebase-memory-cli projects --json\n");
    printf("\nAdministration:\n");
    printf("  codebase-memory-cli allow-root [--approve-sensitive | --approve-broad] <path>\n");
    printf("  codebase-memory-cli allow-root --approve-manifest <project> | --list\n");
    printf("  codebase-memory-cli install [-y|-n] [--force] [--dry-run] [--dir=<path>] "
           "[--skip-config] [--hooks|--no-hooks]\n");
    printf("                                      [--clients=<tokens>]  Run "
           "'install --clients' to list tokens\n");
    printf("  codebase-memory-cli install-hooks [--dry-run] [--plan] [--clients=<list>]\n");
    printf("  codebase-memory-cli uninstall [-y|-n] [--dry-run] [--dir=<path>] "
           "[--delete-indexes]\n");
    printf("  codebase-memory-cli update [-y|-n]\n");
    printf("  codebase-memory-cli config <list|get|set|reset>\n");
    printf("  codebase-memory-cli daemon start [--open] [--port=N] | stop | status [--json]\n");
    printf("  codebase-memory-cli doctor [--deep] [--json]\n");
    printf("  codebase-memory-cli test-impact <publish|select> ...   CI test selection "
           "(in process)\n");
    printf("\nGlobal:\n");
    printf("  --version    Print version\n");
    printf("  --help       Print this help\n");
    printf("\nMachine use:\n");
    printf("  Add --json to canonical commands for machine-readable output.\n");
    printf("  Progress and diagnostics are written to stderr.\n");
    printf("\nCompatibility:\n");
    printf("  codebase-memory-cli cli <tool> ... remains temporarily available for "
           "migration/parity.\n");
}

/* ── Main ───────────────────────────────────────────────────────── */

/* Try to handle a subcommand (cli/install/uninstall/update/config/--version/--help).
 * Returns -1 if no subcommand matched, otherwise the exit code. */
/* `allow-root [--approve-sensitive | --approve-broad] <path>` — record an
 * indexing root.
 *
 * Enrollment lives here, in a command a person types, and deliberately nowhere
 * else: the whole point of the grant store is that neither an indexed repository
 * nor a tool caller can widen its own boundary. A confirmation delivered through an
 * agent-controlled product surface could be answered by the same agent that may have been
 * influenced, so it would not be a human decision at all. `--approve-broad` records the same
 * human decision for one exact root refused as too broad (for example `/work` or `/app`); it
 * is listed and revocable like every other explicit grant. */
static int main_run_allow_root(int argc, char **argv) {
    for (int i = 0; i < argc; i++) {
        if (argv[i] && (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0)) {
            printf("Usage: codebase-memory-cli allow-root [--approve-sensitive | "
                   "--approve-broad] <path>\n"
                   "       codebase-memory-cli allow-root --approve-manifest <project>\n"
                   "       codebase-memory-cli allow-root --list\n\n"
                   "Records an indexing root for this account (or lists/approves existing\n"
                   "grants). Enrollment is a human action and is never performed by an\n"
                   "indexed repository or a tool caller.\n\n"
                   "Options:\n"
                   "  --approve-sensitive  Record this root even if it is flagged sensitive\n"
                   "  --approve-broad      Record this root even if it is refused as too broad\n"
                   "  --approve-manifest   Approve the manifest shipped by <project>\n"
                   "  --list               List recorded roots\n"
                   "  -h, --help           Show this help and exit\n");
            return 0;
        }
    }
    const char *path = NULL;
    bool approve_sensitive = false;
    bool approve_broad = false;
    bool list_only = false;
    bool approve_manifest = false;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--approve-sensitive") == 0) {
            approve_sensitive = true;
        } else if (strcmp(argv[i], "--approve-broad") == 0) {
            approve_broad = true;
        } else if (strcmp(argv[i], "--list") == 0) {
            list_only = true;
        } else if (strcmp(argv[i], "--approve-manifest") == 0) {
            approve_manifest = true;
        } else if (argv[i][0] == '-') {
            (void)fprintf(stderr, "error: unknown option: %s\n", argv[i]);
            return EXIT_FAILURE;
        } else if (!path) {
            path = argv[i];
        } else {
            (void)fprintf(stderr, "error: only one path may be given\n");
            return EXIT_FAILURE;
        }
    }

    const char *cache_dir = cbm_workspace_cache_dir();
    if (!cache_dir || !cache_dir[0]) {
        (void)fprintf(stderr, "error: cache directory could not be resolved\n");
        return EXIT_FAILURE;
    }

    if (list_only || !path) {
        char listing[CBM_SZ_8K];
        if (cbm_workspace_grant_list(cache_dir, listing, sizeof(listing))) {
            printf("allowed roots:\n%s", listing);
        } else {
            printf("no allowed roots recorded — indexing is unconfined apart from the "
                   "always-refused roots (see docs/CONFIGURATION.md)\n");
        }
        if (!path && !list_only) {
            (void)fprintf(stderr,
                          "usage: codebase-memory-cli allow-root [--approve-sensitive | "
                          "--approve-broad] <path>\n"
                          "       codebase-memory-cli allow-root --approve-manifest <project>\n"
                          "       codebase-memory-cli allow-root --list\n");
            return EXIT_FAILURE;
        }
        return 0;
    }

    if (approve_manifest) {
        /* Approve the manifest a project ships, keyed to its current content. The
         * file only ever requests; this is the human action that grants. */
        char canonical_project[CBM_PATH_MAX];
        if (!cbm_canonical_path(path, canonical_project, sizeof(canonical_project))) {
            (void)fprintf(stderr, "error: cannot resolve path: %s\n", path);
            return EXIT_FAILURE;
        }
        char merr[CBM_SZ_1K];
        if (!cbm_workspace_manifest_approve(cache_dir, cbm_workspace_home_dir(), canonical_project,
                                            merr, sizeof(merr))) {
            (void)fprintf(stderr, "refused: %s\n", merr[0] ? merr : "manifest not approvable");
            return EXIT_FAILURE;
        }
        printf("manifest approved for %s\n", canonical_project);
        printf("note: editing %s lapses this approval and it must be granted again.\n",
               CBM_WS_MANIFEST_NAME);
        return 0;
    }

    /* Canonicalize before recording: the policy is defined over resolved paths,
     * and a grant stored as a symlink would not match the resolved repo path the
     * indexer later presents. */
    char canonical[CBM_PATH_MAX];
    if (!cbm_canonical_path(path, canonical, sizeof(canonical))) {
        (void)fprintf(stderr, "error: cannot resolve path: %s\n", path);
        return EXIT_FAILURE;
    }
    if (!cbm_is_dir(canonical)) {
        (void)fprintf(stderr, "error: not a directory: %s\n", canonical);
        return EXIT_FAILURE;
    }

    char err[CBM_SZ_1K];
    if (!cbm_workspace_grant_add(cache_dir, cbm_workspace_home_dir(), canonical, approve_sensitive,
                                 approve_broad, err, sizeof(err))) {
        (void)fprintf(stderr, "refused: %s\n", err[0] ? err : "not an allowable root");
        return EXIT_FAILURE;
    }
    printf("allowed root recorded: %s\n", canonical);
    printf("note: with at least one root recorded, indexing is now confined to the "
           "recorded roots.\n");
    return 0;
}

static int handle_subcommand(int argc, char **argv, cbm_project_lock_manager_t *project_locks,
                             main_local_maintenance_context_t *maintenance_context) {
    if (argc <= 1) {
        print_help();
        return 0;
    }
    /* A named command owns its --help before global help is considered. */
    int named_help_result = 0;
    if (dispatch_named_help(argc, argv, project_locks, maintenance_context, &named_help_result)) {
        return named_help_result;
    }
    /* First scan: global flags */
    for (int i = SKIP_ONE; i < argc; i++) {
        if (strcmp(argv[i], "--profile") == 0) {
            cbm_profile_enable();
        }
    }
    /* `daemon` commands are dispatched before this function in the
     * daemon-control role, but `daemon --help` is classified stateless and
     * lands here. Answer it with the daemon usage instead of the top-level
     * help the generic --help scan below would print. Only the first command
     * token counts, so `cli daemon --help` keeps its own meaning. */
    int first_command = SKIP_ONE;
    while (first_command < argc && strcmp(argv[first_command], "--profile") == 0) {
        first_command++;
    }
    if (first_command < argc && strcmp(argv[first_command], "daemon") == 0) {
        for (int i = first_command + SKIP_ONE; i < argc; i++) {
            if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
                printf("Usage: codebase-memory-cli daemon start [--open] [--port=N] | stop | "
                       "status [--json]\n\n"
                       "Options:\n"
                       "  --open        start: enable the UI and open it in a browser\n"
                       "  --port=N      start: enable the UI on port N\n"
                       "  --json        status: print machine-readable output\n"
                       "  -h, --help    Show this help and exit\n");
                return 0;
            }
        }
    }
    for (int i = SKIP_ONE; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0) {
            printf("codebase-memory-cli %s\n", CBM_VERSION);
            return 0;
        }
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_help();
            return 0;
        }
        if (strcmp(argv[i], "allow-root") == 0) {
            return main_run_allow_root(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "doctor") == 0) {
            return main_run_doctor(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        const cbm_cli_command_alias_t *alias = cli_command_alias_find(argv[i]);
        if (alias) {
            cbm_mem_init_with_cap(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram),
                                  cbm_index_worker_memory_budget_bytes());
            return run_named_cli(alias, argc - i - SKIP_ONE, argv + i + SKIP_ONE, project_locks,
                                 maintenance_context);
        }
        if (strcmp(argv[i], "cli") == 0) {
            cbm_mem_init_with_cap(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram),
                                  cbm_index_worker_memory_budget_bytes());
            (void)fprintf(stderr,
                          "warning: 'cli <tool>' is a temporary compatibility interface; prefer "
                          "the named commands shown by --help.\n");
            return run_cli(argc - i - SKIP_ONE, argv + i + SKIP_ONE, project_locks,
                           maintenance_context, false);
        }
        if (strcmp(argv[i], "hook-augment") == 0) {
            cbm_mem_init(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram));
            return cbm_cmd_hook_augment(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "test-impact") == 0) {
            /* In process, no daemon: the CI surface of the test-impact engine. */
            cbm_mem_init(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram));
            return cbm_test_impact_cli(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "install") == 0) {
            return cbm_cmd_install(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "install-hooks") == 0) {
            return cbm_cmd_install_hooks(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "uninstall") == 0) {
            return cbm_cmd_uninstall(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "update") == 0) {
            return cbm_cmd_update(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
        if (strcmp(argv[i], "config") == 0) {
            return cbm_cmd_config(argc - i - SKIP_ONE, argv + i + SKIP_ONE);
        }
    }
    (void)fprintf(stderr, "error: unknown command '%s'\n", argv[1]);
    (void)fprintf(stderr, "hint: run 'codebase-memory-cli --help' for available commands\n");
    return EXIT_FAILURE;
}

/* Install platform-specific signal handlers. */
static void setup_signal_handlers(void) {
#ifdef _WIN32
    signal(SIGTERM, signal_handler);
    signal(SIGINT, signal_handler);
#else
    struct sigaction sa = {0};
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
#endif
}

#ifdef _WIN32
/* On Windows the CRT hands main() an argv encoded in the active ANSI code page, so a
 * non-ASCII CLI argument (e.g. a repo path like café_日本語_repo) is mangled before the
 * program ever sees it — the documented `cli index_repository "<json>"` then fails with
 * "repo_path is required" (#423/#20). Rebuild argv from the wide command line
 * (GetCommandLineW → CommandLineToArgvW) and convert each element to UTF-8 so the rest
 * of the program receives the same UTF-8 bytes it gets on POSIX. Returns a
 * NULL-terminated argv and sets *out_argc, or NULL on any failure (caller then keeps
 * the original narrow argv). The returned block lives for the whole process (argv must
 * stay valid until exit), so it is intentionally never freed. */
static char **cbm_win_utf8_argv(int *out_argc) {
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv) {
        return NULL;
    }
    if (wargc <= 0) {
        LocalFree(wargv);
        return NULL;
    }
    char **u8argv = (char **)calloc((size_t)wargc + 1, sizeof(char *));
    if (!u8argv) {
        LocalFree(wargv);
        return NULL;
    }
    for (int i = 0; i < wargc; i++) {
        u8argv[i] = cbm_wide_to_utf8(wargv[i]);
        if (!u8argv[i]) {
            for (int j = 0; j < i; j++) {
                free(u8argv[j]);
            }
            free(u8argv);
            LocalFree(wargv);
            return NULL;
        }
    }
    LocalFree(wargv);
    *out_argc = wargc;
    return u8argv; /* NULL-terminated (calloc'd wargc+1) */
}
#endif /* _WIN32 */

static bool main_resolve_executable(const char *argv0, char out[MAIN_PATH_CAP]) {
    char resolved[MAIN_PATH_CAP];
    return cbm_http_server_resolve_binary_path(argv0, resolved, sizeof(resolved)) &&
           cbm_canonical_path(resolved, out, MAIN_PATH_CAP);
}

typedef enum {
    MAIN_BUILD_IDENTITY_OK = 0,
    MAIN_BUILD_IDENTITY_INVALID_OUTPUT,
    MAIN_BUILD_IDENTITY_PROCESS_FINGERPRINT,
    MAIN_BUILD_IDENTITY_CACHE_RESOLVE,
    MAIN_BUILD_IDENTITY_CACHE_CANONICALIZE,
    MAIN_BUILD_IDENTITY_CACHE_PRIVATE,
    MAIN_BUILD_IDENTITY_CACHE_ENVIRONMENT,
} main_build_identity_status_t;

static const char *main_build_identity_status_name(main_build_identity_status_t status) {
    switch (status) {
    case MAIN_BUILD_IDENTITY_OK:
        return "ok";
    case MAIN_BUILD_IDENTITY_INVALID_OUTPUT:
        return "identity-output";
    case MAIN_BUILD_IDENTITY_PROCESS_FINGERPRINT:
        return "process-fingerprint";
    case MAIN_BUILD_IDENTITY_CACHE_RESOLVE:
        return "cache-resolve";
    case MAIN_BUILD_IDENTITY_CACHE_CANONICALIZE:
        return "cache-canonicalize";
    case MAIN_BUILD_IDENTITY_CACHE_PRIVATE:
        return "cache-private";
    case MAIN_BUILD_IDENTITY_CACHE_ENVIRONMENT:
        return "cache-environment";
    }
    return "identity-unknown";
}

/* capture_image false (hook clients, #2683) leaves build_fingerprint NULL:
 * the caller adopts the active cohort's build and the daemon proves the
 * image, so the process never hashes its own executable. */
static main_build_identity_status_t main_build_identity_ex(cbm_daemon_build_identity_t *identity,
                                                           bool capture_image) {
    if (!identity) {
        return MAIN_BUILD_IDENTITY_INVALID_OUTPUT;
    }
    const char *fingerprint = NULL;
    if (capture_image) {
        if (!cbm_index_supervisor_capture_build_fingerprint()) {
            return MAIN_BUILD_IDENTITY_PROCESS_FINGERPRINT;
        }
        fingerprint = cbm_index_supervisor_build_fingerprint();
        if (!fingerprint) {
            return MAIN_BUILD_IDENTITY_PROCESS_FINGERPRINT;
        }
    }
    const char *cache = cbm_resolve_cache_dir();
    char canonical_cache[MAIN_PATH_CAP];
    static char cache_fingerprint[CBM_SHA256_HEX_LEN + 1];
    if (!cache || !cache[0]) {
        return MAIN_BUILD_IDENTITY_CACHE_RESOLVE;
    }
    /* Preserve one intentional alias spelling at the process boundary: an
     * existing directory (including a symlink supplied by the user) is
     * resolved first. Only a genuinely absent root goes through mkdir_p's
     * component-by-component no-follow creation path. The process then uses
     * only the resulting canonical path, so retargeting the original alias
     * cannot move storage after cohort admission. */
    bool cache_ready = cbm_canonical_path(cache, canonical_cache, sizeof(canonical_cache));
    if (!cache_ready && cbm_mkdir_p_ex(cache, 0700, CBM_MKDIR_FOLLOW_OWNED)) {
        cache_ready = cbm_canonical_path(cache, canonical_cache, sizeof(canonical_cache));
    }
    if (!cache_ready || !cbm_is_dir(canonical_cache)) {
        return MAIN_BUILD_IDENTITY_CACHE_CANONICALIZE;
    }
    cbm_normalize_path_sep(canonical_cache);
    /* Admission is account-scoped, so its storage authority must be too.
     * Harden the canonical object before hashing it. Replacement of this
     * owner-only path by the same already-compromised OS account is outside
     * the v1 threat boundary; cross-account and unsafe filesystem states fail
     * here before any daemon/cohort state is opened. */
    if (!cbm_daemon_ipc_private_directory_secure(canonical_cache)) {
        return MAIN_BUILD_IDENTITY_CACHE_PRIVATE;
    }
    /* Every cache consumer in this process must use the exact path whose
     * fingerprint joins the account-wide cohort. Keeping an original symlink
     * spelling in the environment would let a later retarget move storage
     * while the process still advertises the old canonical root. */
    if (cbm_setenv("CBM_CACHE_DIR", canonical_cache, 1) != 0) {
        return MAIN_BUILD_IDENTITY_CACHE_ENVIRONMENT;
    }
    cbm_sha256_hex(canonical_cache, strlen(canonical_cache), cache_fingerprint);
    *identity = (cbm_daemon_build_identity_t){
        .semantic_version = CBM_VERSION,
        .build_fingerprint = fingerprint,
        .cache_fingerprint = cache_fingerprint,
        .protocol_abi = CBM_DAEMON_RUNTIME_WIRE_ABI,
        .store_abi = 1,
        .feature_abi = 1,
    };
    return MAIN_BUILD_IDENTITY_OK;
}

static main_build_identity_status_t main_build_identity(cbm_daemon_build_identity_t *identity) {
    return main_build_identity_ex(identity, true);
}

static uint64_t main_deadline_after(uint32_t timeout_ms) {
    uint64_t now_ms = cbm_now_ms();
    return now_ms > UINT64_MAX - timeout_ms ? UINT64_MAX : now_ms + timeout_ms;
}

/* The coordination endpoint lives under the runtime parent, not the cache, so
 * a refusal here is not fixed by moving CBM_CACHE_DIR. */
static void main_print_runtime_dir_hint(void) {
    (void)fprintf(stderr,
                  "codebase-memory-cli: the coordination directory lives under the runtime "
                  "parent (default %%LOCALAPPDATA%% on Windows, /tmp elsewhere), not the cache. "
                  "If its permissions are not acceptable and cannot be changed, set "
                  "CBM_RUNTIME_DIR to an owner-private directory (and CBM_CACHE_DIR for the "
                  "cache); see docs/CONFIGURATION.md.\n");
}

static cbm_daemon_ipc_endpoint_t *main_daemon_endpoint_new(void) {
    const char *runtime_parent = NULL;
#ifdef CBM_ENABLE_TEST_SEAMS
    /* Product daemon coordination is deliberately account-wide. Product-level
     * lifecycle guards need an isolated rendezvous namespace so they cannot
     * attach to or retire a developer's real daemon while exercising exact
     * start/open/stop behavior. The seam is opt-in at compile time and the
     * detached child inherits the same environment value. */
    char seam_runtime_parent[MAIN_PATH_CAP];
    runtime_parent = cbm_safe_getenv("CBM_TEST_DAEMON_RUNTIME_PARENT", seam_runtime_parent,
                                     sizeof(seam_runtime_parent), NULL);
#endif
    return cbm_daemon_bootstrap_endpoint_new(runtime_parent);
}

static bool main_doctor_db_name(const char *name) {
    if (!name) {
        return false;
    }
    size_t len = strlen(name);
    return len > 3U && strcmp(name + len - 3U, ".db") == 0 && name[0] != '_';
}

typedef struct {
    size_t discovered;
    size_t other; /* readable SQLite files that are not project stores */
    size_t readable;
    size_t unreadable;
    size_t healthy;
    size_t transient;
    size_t corrupt;
} main_doctor_store_summary_t;

static main_doctor_store_summary_t main_doctor_scan_stores(const char *cache_dir, bool deep) {
    main_doctor_store_summary_t summary = {0};
    cbm_dir_t *dir = cache_dir ? cbm_opendir(cache_dir) : NULL;
    if (!dir) {
        return summary;
    }
    cbm_dirent_t *entry = NULL;
    while ((entry = cbm_readdir(dir)) != NULL) {
        if (!main_doctor_db_name(entry->name)) {
            continue;
        }
        char path[MAIN_PATH_CAP];
        if (snprintf(path, sizeof(path), "%s/%s", cache_dir, entry->name) >= (int)sizeof(path)) {
            summary.discovered++;
            summary.unreadable++;
            continue;
        }
        cbm_store_t *store = cbm_store_open_path_query(path);
        if (!store) {
            summary.discovered++;
            summary.unreadable++;
            continue;
        }
        /* The cache directory also holds other application databases (the UI
         * activity log). Only a readable SQLite file without a projects table
         * is skipped; a file whose schema cannot be read stays a store
         * failure so real damage is never hidden. */
        cbm_store_schema_kind_t kind = cbm_store_schema_kind(store);
        if (kind == CBM_STORE_SCHEMA_FOREIGN) {
            summary.other++;
            cbm_store_close(store);
            continue;
        }
        summary.discovered++;
        summary.readable++;
        if (kind == CBM_STORE_SCHEMA_UNREADABLE) {
            if (deep) {
                summary.corrupt++;
            } else {
                summary.unreadable++;
            }
            cbm_store_close(store);
            continue;
        }
        if (kind == CBM_STORE_SCHEMA_TRANSIENT) {
            if (deep) {
                summary.transient++;
            } else {
                summary.unreadable++;
            }
            cbm_store_close(store);
            continue;
        }
        cbm_project_t *projects = NULL;
        int project_count = 0;
        if (!deep) {
            if (cbm_store_list_projects(store, &projects, &project_count) == CBM_STORE_OK &&
                project_count > 0) {
                summary.healthy++;
            } else {
                summary.unreadable++;
            }
            cbm_store_free_projects(projects, project_count);
        } else {
            cbm_integrity_verdict_t verdict = cbm_store_check_integrity_verdict(store);
            if (verdict == CBM_INTEGRITY_OK) {
                summary.healthy++;
            } else if (verdict == CBM_INTEGRITY_TRANSIENT) {
                summary.transient++;
            } else {
                summary.corrupt++;
            }
        }
        cbm_store_close(store);
    }
    cbm_closedir(dir);
    return summary;
}

static int main_run_doctor(int argc, char **argv) {
    bool deep = false;
    bool json = false;
    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--deep") == 0) {
            deep = true;
        } else if (strcmp(argv[i], "--json") == 0 || strcmp(argv[i], "--format=json") == 0) {
            json = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("doctor — inspect Codebase Memory runtime health without repairing it\n\n");
            printf("Usage:\n  codebase-memory-cli doctor [--deep] [--json]\n\n");
            printf("--deep performs an expensive integrity verdict for each project database.\n");
            printf("BUSY/LOCKED integrity outcomes are reported as transient, never corrupt.\n");
            return EXIT_SUCCESS;
        } else {
            (void)fprintf(stderr, "error: unknown doctor option: %s\n", argv[i]);
            return EXIT_FAILURE;
        }
    }

    const char *cache = cbm_resolve_cache_dir();
    bool cache_present = cache && cache[0] && cbm_is_dir(cache);
    bool cache_secure = cache_present && cbm_daemon_ipc_private_directory_secure(cache);
    main_doctor_store_summary_t stores = main_doctor_scan_stores(cache, deep);
    cbm_reliability_summary_t reliability = {0};
    (void)cbm_reliability_read_summary(cache_present ? cache : NULL, 0, &reliability);

    bool watcher_enabled = true;
    if (cache_present) {
        cbm_config_t *runtime_config = cbm_config_open(cache);
        if (runtime_config) {
            watcher_enabled = cbm_config_watcher_enabled(runtime_config);
            cbm_config_close(runtime_config);
        }
    }
    cbm_ui_config_t ui_config;
    cbm_ui_config_load(&ui_config);

    cbm_daemon_build_identity_t identity = {0};
    main_build_identity_status_t identity_status =
        cache_present ? main_build_identity(&identity) : MAIN_BUILD_IDENTITY_CACHE_RESOLVE;
    bool identity_ok = identity_status == MAIN_BUILD_IDENTITY_OK;
    cbm_daemon_runtime_status_t daemon_status = {0};
    bool daemon_running = false;
    bool daemon_probe_ok = false;
    cbm_daemon_ipc_endpoint_t *endpoint = identity_ok ? main_daemon_endpoint_new() : NULL;
    if (endpoint) {
        daemon_probe_ok = cbm_daemon_runtime_request_status(
            endpoint, &identity, MAIN_CONNECT_TIMEOUT_MS, &daemon_status);
        daemon_running = daemon_probe_ok;
        cbm_daemon_ipc_endpoint_free(endpoint);
    }

    bool store_ok = stores.unreadable == 0 && stores.corrupt == 0;
    bool healthy = cache_present && cache_secure && identity_ok && store_ok;
    const char *overall = healthy ? (stores.transient ? "busy" : "healthy") : "degraded";
    if (stores.corrupt) {
        overall = "corrupt";
    }

    if (json) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
        yyjson_mut_val *build = doc ? yyjson_mut_obj(doc) : NULL;
        yyjson_mut_val *cache_obj = doc ? yyjson_mut_obj(doc) : NULL;
        yyjson_mut_val *daemon = doc ? yyjson_mut_obj(doc) : NULL;
        yyjson_mut_val *store = doc ? yyjson_mut_obj(doc) : NULL;
        yyjson_mut_val *config = doc ? yyjson_mut_obj(doc) : NULL;
        yyjson_mut_val *events = doc ? yyjson_mut_obj(doc) : NULL;
        yyjson_mut_val *event_counts = doc ? yyjson_mut_obj(doc) : NULL;
        if (!doc || !root || !build || !cache_obj || !daemon || !store || !config || !events ||
            !event_counts) {
            if (doc)
                yyjson_mut_doc_free(doc);
            (void)fprintf(stderr, "error: doctor result allocation failed\n");
            return EXIT_FAILURE;
        }
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_bool(doc, root, "ok",
                                healthy && stores.transient == 0 && stores.corrupt == 0);
        yyjson_mut_obj_add_strcpy(doc, root, "status", overall);
        yyjson_mut_obj_add_bool(doc, root, "deep", deep);
        yyjson_mut_obj_add_strcpy(doc, build, "version", CBM_VERSION);
        yyjson_mut_obj_add_bool(doc, build, "identity_ok", identity_ok);
        yyjson_mut_obj_add_strcpy(doc, build, "identity_status",
                                  main_build_identity_status_name(identity_status));
        yyjson_mut_obj_add_val(doc, root, "build", build);
        yyjson_mut_obj_add_strcpy(doc, cache_obj, "path", cache ? cache : "");
        yyjson_mut_obj_add_bool(doc, cache_obj, "present", cache_present);
        yyjson_mut_obj_add_bool(doc, cache_obj, "secure", cache_secure);
        yyjson_mut_obj_add_val(doc, root, "cache", cache_obj);
        yyjson_mut_obj_add_bool(doc, daemon, "reachable", daemon_running);
        yyjson_mut_obj_add_bool(doc, daemon, "probe_ok", daemon_probe_ok);
        if (daemon_running) {
            yyjson_mut_obj_add_uint(doc, daemon, "pid", daemon_status.daemon_pid);
            yyjson_mut_obj_add_uint(doc, daemon, "clients", daemon_status.committed_clients);
            yyjson_mut_obj_add_bool(doc, daemon, "stopping", daemon_status.stopping);
            yyjson_mut_obj_add_strcpy(doc, daemon, "version", daemon_status.semantic_version);
        }
        yyjson_mut_obj_add_val(doc, root, "daemon", daemon);
        yyjson_mut_obj_add_uint(doc, store, "databases", stores.discovered);
        yyjson_mut_obj_add_uint(doc, store, "other_databases", stores.other);
        yyjson_mut_obj_add_uint(doc, store, "readable", stores.readable);
        yyjson_mut_obj_add_uint(doc, store, "unreadable", stores.unreadable);
        yyjson_mut_obj_add_uint(doc, store, deep ? "integrity_ok" : "schema_readable",
                                stores.healthy);
        yyjson_mut_obj_add_uint(doc, store, "transient", stores.transient);
        yyjson_mut_obj_add_uint(doc, store, "corrupt", stores.corrupt);
        yyjson_mut_obj_add_val(doc, root, "store", store);
        yyjson_mut_obj_add_bool(doc, config, "watcher_enabled", watcher_enabled);
        yyjson_mut_obj_add_bool(doc, config, "ui_enabled", ui_config.ui_enabled);
        yyjson_mut_obj_add_int(doc, config, "ui_port", ui_config.ui_port);
        yyjson_mut_obj_add_val(doc, root, "config", config);
        yyjson_mut_obj_add_uint(doc, events, "files_scanned", reliability.files_scanned);
        yyjson_mut_obj_add_uint(doc, events, "records", reliability.records);
        yyjson_mut_obj_add_uint(doc, events, "malformed_records", reliability.malformed_records);
        yyjson_mut_obj_add_bool(doc, events, "truncated", reliability.truncated);
        for (int event = 0; event < CBM_RELIABILITY_EVENT_COUNT; ++event) {
            if (reliability.counts[event] == 0)
                continue;
            yyjson_mut_obj_add_uint(doc, event_counts, cbm_reliability_event_name(event),
                                    reliability.counts[event]);
        }
        yyjson_mut_obj_add_val(doc, events, "counts", event_counts);
        yyjson_mut_obj_add_val(doc, root, "reliability_events", events);
        char *encoded = yyjson_mut_write(doc, 0, NULL);
        yyjson_mut_doc_free(doc);
        if (!encoded) {
            (void)fprintf(stderr, "error: doctor result encoding failed\n");
            return EXIT_FAILURE;
        }
        printf("%s\n", encoded);
        free(encoded);
    } else {
        printf("Codebase Memory doctor: %s%s\n", overall, deep ? " (deep)" : "");
        printf("  build:  %s (%s)\n", CBM_VERSION,
               main_build_identity_status_name(identity_status));
        printf("  cache:  %s [%s, %s]\n", cache ? cache : "unresolved",
               cache_present ? "present" : "missing",
               cache_secure ? "private" : "unsafe/unverified");
        if (daemon_running) {
            printf("  daemon: reachable, pid=%u, clients=%u%s\n", daemon_status.daemon_pid,
                   daemon_status.committed_clients, daemon_status.stopping ? ", stopping" : "");
        } else {
            printf("  daemon: not reachable (optional for direct reads)\n");
        }
        printf("  config: watcher=%s, ui=%s, ui_port=%d\n",
               watcher_enabled ? "enabled" : "disabled",
               ui_config.ui_enabled ? "enabled" : "disabled", ui_config.ui_port);
        printf("  store:  %zu database(s), %zu readable, %zu unreadable", stores.discovered,
               stores.readable, stores.unreadable);
        if (deep) {
            printf(", %zu integrity-ok, %zu transient/busy, %zu corrupt", stores.healthy,
                   stores.transient, stores.corrupt);
        }
        if (stores.other > 0) {
            printf(", %zu other (not project stores, skipped)", stores.other);
        }
        printf("\n");
        if (reliability.records > 0 || reliability.malformed_records > 0) {
            printf("  events: %zu record(s) across %zu file(s)%s", reliability.records,
                   reliability.files_scanned, reliability.truncated ? " (bounded scan)" : "");
            if (reliability.malformed_records > 0) {
                printf(", %zu malformed", reliability.malformed_records);
            }
            printf("\n");
            for (int event = 0; event < CBM_RELIABILITY_EVENT_COUNT; ++event) {
                if (reliability.counts[event] == 0)
                    continue;
                printf("          %s=%" PRIu64 "\n", cbm_reliability_event_name(event),
                       reliability.counts[event]);
            }
        }
        if (!deep) {
            printf("  hint:   use 'codebase-memory-cli doctor --deep' for explicit integrity "
                   "verification\n");
        }
    }

    return stores.corrupt || !healthy ? EXIT_FAILURE : EXIT_SUCCESS;
}

static bool main_cli_flag_present(int argc, char **argv, const char *flag) {
    if (!argv || !flag) {
        return false;
    }
    for (int index = 1; index < argc; index++) {
        if (argv[index] && strcmp(argv[index], flag) == 0) {
            return true;
        }
    }
    return false;
}

static bool main_local_cli_feedback_enabled(int argc, char **argv) {
    bool requested = false;
    requested = main_cli_flag_present(argc, argv, "--progress");
    bool quiet = main_cli_flag_present(argc, argv, "--quiet");
    return cbm_cli_progress_enabled(requested, quiet, cli_isatty(2) != 0);
}

/* Acquire the exclusive startup transition, waiting out whatever currently holds it.
 *
 * try_acquire answers one of three things, and they must not be conflated:
 *    1  acquired
 *   -1  coordination is unsafe or unverifiable — fail now, waiting cannot help
 *    0  BUSY: the lock is held
 *
 * A busy lock always resolves, by one of two routes:
 *   - a live peer holds it, and releases when its command finishes;
 *   - the holder is already dead and the operating system has not finished
 *     reclaiming the lock yet.
 *
 * The second route is Windows-specific and is why this wait needs room. On POSIX
 * the kernel drops flock the instant the owner dies. Windows byte-range locks do
 * not work that way: Microsoft documents that after a process terminates holding
 * one, "the time it takes for the operating system to unlock these locks depends
 * upon available system resources", and that until then "access to these files
 * may be denied". A loaded CI runner is precisely where those resources are
 * scarce, and `tests/windows/test_daemon_stability.py` manufactures the situation
 * deliberately — it hard-kills daemons with `taskkill /F`, including a crash
 * recovery section, so the next client meets a lock whose owner no longer exists.
 *
 * Waiting was previously capped at MAIN_STARTUP_TIMEOUT_MS (10s), which let a
 * clock decide a user-visible outcome: a command was refused with "coordination
 * remained busy" while the only thing wrong was that the OS had not yet swept up
 * after a killed process. Since both routes above terminate, the correct response
 * to busy is to keep waiting; the ceiling below is a backstop against a peer that
 * never finishes, not a budget for healthy contention. Clean exits already
 * release through main_local_transition_close, so this path is only reached after
 * an abrupt termination or under genuine concurrency. */
static int main_local_transition_acquire(const cbm_daemon_ipc_endpoint_t *endpoint, FILE *feedback,
                                         cbm_daemon_ipc_local_transition_t **transition_out) {
    uint64_t ceiling = main_deadline_after(MAIN_STARTUP_CONTENTION_CEILING_MS);
    bool waiting_reported = false;
    for (;;) {
        int status = cbm_daemon_ipc_local_transition_try_acquire(endpoint, transition_out);
        if (status != 0) {
            return status; /* acquired, or a genuine coordination failure */
        }
        if (cbm_now_ms() >= ceiling) {
            return 0; /* still busy after the backstop */
        }
        if (feedback && !waiting_reported) {
            (void)fputs("Waiting for CBM startup coordination...\n", feedback);
            (void)fflush(feedback);
            waiting_reported = true;
        }
        cbm_usleep(10000);
    }
}

static bool main_version_cohort_close(cbm_version_cohort_lease_t **lease,
                                      cbm_version_cohort_manager_t **manager) {
    bool ok = true;
    uint64_t deadline = main_deadline_after(MAIN_COORDINATION_CLEANUP_MS);
    while (lease && *lease) {
        cbm_private_file_lock_status_t status = cbm_version_cohort_lease_release(lease);
        if (status != CBM_PRIVATE_FILE_LOCK_OK) {
            ok = false;
        }
        if (*lease) {
            if (cbm_now_ms() >= deadline) {
                main_coordination_cleanup_fail_stop("cohort_lease_cleanup");
            }
            cbm_usleep(1000);
        }
    }
    deadline = main_deadline_after(MAIN_COORDINATION_CLEANUP_MS);
    while (manager && *manager) {
        cbm_private_file_lock_status_t status = cbm_version_cohort_manager_free(manager);
        if (status != CBM_PRIVATE_FILE_LOCK_OK) {
            ok = false;
        }
        if (*manager) {
            if (cbm_now_ms() >= deadline) {
                main_coordination_cleanup_fail_stop("cohort_manager_cleanup");
            }
            cbm_usleep(1000);
        }
    }
    return ok;
}

static bool main_project_lock_manager_close(cbm_project_lock_manager_t **manager) {
    bool ok = true;
    uint64_t deadline = main_deadline_after(MAIN_COORDINATION_CLEANUP_MS);
    while (manager && *manager) {
        cbm_private_file_lock_status_t status = cbm_project_lock_manager_free(manager);
        if (status != CBM_PRIVATE_FILE_LOCK_OK) {
            ok = false;
        }
        if (*manager) {
            if (cbm_now_ms() >= deadline) {
                main_coordination_cleanup_fail_stop("project_lock_manager_cleanup");
            }
            cbm_usleep(1000);
        }
    }
    return ok;
}

static bool main_local_transition_close(cbm_daemon_ipc_local_transition_t **transition) {
    uint64_t ceiling = main_deadline_after(MAIN_STARTUP_CONTENTION_CEILING_MS);
    uint64_t error_deadline = main_deadline_after(MAIN_COORDINATION_CLEANUP_MS);
    while (transition && *transition) {
        /* Windows teardown reacquires the startup-v2/legacy gates before
         * releasing its participant claim. A live startup owner can hold them
         * beyond the native cleanup deadline. Retain protection and use the
         * acquisition backstop for contention; repeated native errors still
         * get only the short cleanup deadline. Success consumes the handle. */
        int status = cbm_daemon_ipc_local_transition_try_release(transition);
        if (*transition) {
            uint64_t now = cbm_now_ms();
            if (now >= ceiling || (status < 0 && now >= error_deadline)) {
                main_coordination_cleanup_fail_stop("local_transition_cleanup");
            }
            if (status == 0) {
                error_deadline = main_deadline_after(MAIN_COORDINATION_CLEANUP_MS);
            }
            cbm_usleep(status == 0 ? 10000 : 1000);
        }
    }
    return true;
}

static bool main_session_context(const char *preferred_root, char root_out[MAIN_PATH_CAP],
                                 char allowed_out[MAIN_PATH_CAP], const char **allowed_out_ptr) {
    const char *root = preferred_root && preferred_root[0] ? preferred_root : ".";
    if (!cbm_canonical_path(root, root_out, MAIN_PATH_CAP)) {
        return false;
    }
    char configured[MAIN_PATH_CAP];
    const char *allowed = cbm_safe_getenv("CBM_ALLOWED_ROOT", configured, sizeof(configured), NULL);
    if (allowed && allowed[0]) {
        if (!cbm_canonical_path(allowed, allowed_out, MAIN_PATH_CAP)) {
            return false;
        }
        *allowed_out_ptr = allowed_out;
    } else {
        allowed_out[0] = '\0';
        *allowed_out_ptr = NULL;
    }
    return true;
}

static bool main_set_client_context(cbm_daemon_runtime_client_t *client, const char *preferred_root,
                                    const char *hook_event, const char *hook_dialect,
                                    uint32_t timeout_ms) {
    char root[MAIN_PATH_CAP];
    char allowed[MAIN_PATH_CAP];
    const char *allowed_ptr = NULL;
    if (!main_session_context(preferred_root, root, allowed, &allowed_ptr)) {
        return false;
    }
    return cbm_daemon_application_client_set_context(client, root, allowed_ptr, hook_event,
                                                     hook_dialect, timeout_ms) ==
           CBM_DAEMON_RUNTIME_APPLICATION_OK;
}

/* Parse a strict MAJOR.MINOR.PATCH triple; false for anything else (dev
 * builds and prereleases never participate in auto-drain decisions). */
static bool main_semver_triple(const char *text, long out[3]) {
    if (!text || !text[0]) {
        return false;
    }
    char *cursor = NULL;
    out[0] = strtol(text, &cursor, 10);
    if (!cursor || *cursor != '.') {
        return false;
    }
    out[1] = strtol(cursor + 1, &cursor, 10);
    if (!cursor || *cursor != '.') {
        return false;
    }
    out[2] = strtol(cursor + 1, &cursor, 10);
    return cursor && *cursor == '\0';
}

static bool main_semver_newer(const char *candidate, const char *active) {
    long candidate_triple[3];
    long active_triple[3];
    if (!main_semver_triple(candidate, candidate_triple) ||
        !main_semver_triple(active, active_triple)) {
        return false;
    }
    for (int part = 0; part < 3; part++) {
        if (candidate_triple[part] != active_triple[part]) {
            return candidate_triple[part] > active_triple[part];
        }
    }
    return false;
}

/* A conflict refusal plus its remedy (#2277), joined by one space. */
#define MAIN_CLIENT_FAILURE_DETAIL_CAP \
    (CBM_DAEMON_CONFLICT_MESSAGE_SIZE + CBM_DAEMON_CONFLICT_REMEDY_SIZE + 1U)

/* Surface bootstrap/coordination failures through the invoking CLI process.
 * Protocol-specific stdout framing was retired with the MCP stdio frontend;
 * callers that need structured hook notices use the hook admission path. */
static void main_report_client_failure(const char *detail) {
    (void)fprintf(stderr, "codebase-memory-cli: %s\n", detail);
}

static void main_report_client_bootstrap_failure(const cbm_daemon_bootstrap_result_t *result) {
    const char *message = (result && result->message[0])
                              ? result->message
                              : "CBM daemon connection failed before the session was "
                                "established";
    char detail[MAIN_CLIENT_FAILURE_DETAIL_CAP];
    (void)snprintf(detail, sizeof(detail), "%s%s%s", message,
                   (result && result->remedy[0]) ? " " : "", result ? result->remedy : "");
    main_report_client_failure(detail);
}

/* #2277: a conflict is a legitimate refusal (another build owns the account
 * daemon), but it must name that daemon and the way out. known_active is a
 * STATUS answer the caller already holds; without one this probes STATUS
 * (cross-build by design) itself. When nothing answers, the remedy falls
 * back to pointing at `daemon status`. */
static void main_conflict_remedy_probe(const cbm_daemon_ipc_endpoint_t *endpoint,
                                       const cbm_daemon_build_identity_t *identity,
                                       const cbm_daemon_runtime_status_t *known_active, char *out,
                                       size_t out_size) {
    cbm_daemon_runtime_status_t probed;
    const cbm_daemon_runtime_status_t *active = known_active;
    if (!active && endpoint && identity &&
        cbm_daemon_runtime_request_status(endpoint, identity, MAIN_CONFLICT_STATUS_PROBE_TIMEOUT_MS,
                                          &probed)) {
        active = &probed;
    }
    if (!cbm_daemon_conflict_remedy_format(active, out, out_size)) {
        out[0] = '\0';
    }
}

typedef struct {
    const cbm_daemon_bootstrap_config_t *config;
    bool invoked;
} main_upgrade_quiesce_t;

static cbm_version_cohort_quiesce_result_t main_upgrade_request_quiescence(void *context) {
    main_upgrade_quiesce_t *upgrade = context;
    const cbm_daemon_bootstrap_config_t *config = upgrade ? upgrade->config : NULL;
    if (!upgrade || !config || !config->endpoint || !config->identity) {
        return CBM_VERSION_COHORT_QUIESCE_ERROR;
    }
    upgrade->invoked = true;
    cbm_daemon_runtime_activation_result_t drain = {0};
    (void)cbm_daemon_runtime_request_activation_shutdown(config->endpoint, config->identity,
                                                         CBM_DAEMON_RUNTIME_ACTIVATION_UPDATE,
                                                         MAIN_CLIENT_STARTUP_TIMEOUT_MS, &drain);
    /* The cohort barrier remains the drain proof if the one-shot ACK is lost. */
    return CBM_VERSION_COHORT_QUIESCE_REQUESTED;
}

static bool main_cache_path_matches(const char *path, const char *expected_fingerprint) {
    if (!path || !path[0] || !expected_fingerprint) {
        return false;
    }
    char fingerprint[CBM_DAEMON_BUILD_FINGERPRINT_SIZE];
    cbm_sha256_hex(path, strlen(path), fingerprint);
    return strcmp(fingerprint, expected_fingerprint) == 0;
}

/* Stream the quoted path: two maximum-length roots must not pass through
 * the frozen 512-byte rendezvous message or a truncating concatenation. */
static void main_print_cache_path(const char *path) {
    enum { ASCII_SPACE = 0x20, ASCII_DELETE = 0x7f };
    (void)fputc('"', stderr);
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        switch (*p) {
        case '"':
        case '\\':
            (void)fputc('\\', stderr);
            (void)fputc(*p, stderr);
            break;
        case '\n':
            (void)fputs("\\n", stderr);
            break;
        case '\r':
            (void)fputs("\\r", stderr);
            break;
        case '\t':
            (void)fputs("\\t", stderr);
            break;
        case '\b':
            (void)fputs("\\b", stderr);
            break;
        case '\f':
            (void)fputs("\\f", stderr);
            break;
        default:
            if (*p < ASCII_SPACE || *p == ASCII_DELETE) {
                (void)fprintf(stderr, "\\u%04x", (unsigned)*p);
            } else {
                (void)fputc(*p, stderr);
            }
        }
    }
    (void)fputc('"', stderr);
}

/* Client-only diagnostics: cohort records and durable logs retain hashes.
 * A daemon may have turned over since rejection; prove the returned path
 * belongs to the rejected cache/build before attributing it to that conflict. */
static bool main_report_cache_conflict(const cbm_daemon_ipc_endpoint_t *endpoint,
                                       const cbm_daemon_build_identity_t *identity,
                                       const cbm_daemon_conflict_t *conflict) {
    if (conflict->status != CBM_DAEMON_HELLO_CACHE_CONFLICT) {
        return false;
    }
    char requested[MAIN_PATH_CAP] = "";
    const char *cache = cbm_resolve_cache_dir();
    if (cache) {
        (void)snprintf(requested, sizeof(requested), "%s", cache);
    }
    cbm_daemon_runtime_status_details_t details;
    bool known = cbm_daemon_runtime_request_status_details(
        endpoint, identity, MAIN_CONFLICT_STATUS_PROBE_TIMEOUT_MS, &details);
    bool paths_known =
        known &&
        strcmp(details.status.build_fingerprint, conflict->active_build_fingerprint) == 0 &&
        main_cache_path_matches(details.cache_directory, conflict->active_cache_fingerprint) &&
        main_cache_path_matches(requested, conflict->requested_cache_fingerprint);
    if (paths_known) {
        (void)fputs("codebase-memory-cli: CBM could not start because the active account daemon "
                    "uses a different cache directory.\n  requested cache: ",
                    stderr);
        main_print_cache_path(requested);
        (void)fputs("\n  daemon cache: ", stderr);
        main_print_cache_path(details.cache_directory);
        (void)fputs("\nClose all CBM sessions and commands, then retry with one consistent "
                    "CBM_CACHE_DIR.",
                    stderr);
    } else {
        char message[CBM_DAEMON_CONFLICT_MESSAGE_SIZE];
        if (!cbm_daemon_conflict_format(conflict, message, sizeof(message))) {
            return false;
        }
        (void)fprintf(stderr, "codebase-memory-cli: %s Cache paths unavailable or unverified.",
                      message);
    }
    char remedy[CBM_DAEMON_CONFLICT_REMEDY_SIZE];
    if (cbm_daemon_conflict_remedy_format(known ? &details.status : NULL, remedy, sizeof(remedy))) {
        (void)fprintf(stderr, " %s", remedy);
    }
    (void)fputc('\n', stderr);
    return true;
}

static void main_report_cohort_failure(const cbm_daemon_ipc_endpoint_t *endpoint,
                                       const cbm_daemon_build_identity_t *identity,
                                       cbm_version_cohort_status_t status,
                                       const cbm_daemon_conflict_t *conflict, const char *fallback,
                                       bool probe) {
    char message[CBM_DAEMON_CONFLICT_MESSAGE_SIZE];
    bool formatted = status == CBM_VERSION_COHORT_CONFLICT &&
                     cbm_daemon_conflict_format(conflict, message, sizeof(message));
    char remedy[CBM_DAEMON_CONFLICT_REMEDY_SIZE] = "";
    if (status == CBM_VERSION_COHORT_CONFLICT) {
        (void)cbm_version_cohort_log_conflict(conflict);
        /* Hooks fail open on a tight budget; they skip both probes. */
        if (probe) {
            if (main_report_cache_conflict(endpoint, identity, conflict)) {
                return;
            }
            main_conflict_remedy_probe(endpoint, identity, NULL, remedy, sizeof(remedy));
        }
    }
    (void)fprintf(stderr, "codebase-memory-cli: %s%s%s\n", formatted ? message : fallback,
                  remedy[0] ? " " : "", remedy);
}

/* Client bootstrap with the upgrade policy: a CONFLICT against a PERMANENT
 * daemon of a strictly OLDER release is resolved by draining that daemon
 * (the same authenticated path install/update use) and retrying once. A
 * manual binary swap therefore self-heals exactly like the ephemeral
 * lifecycle used to, instead of deadlocking behind the pinned daemon. Same-
 * or newer-build daemons and dev builds are never auto-drained. */
static cbm_daemon_bootstrap_status_t main_client_bootstrap_with_upgrade(
    const cbm_daemon_bootstrap_config_t *config, cbm_daemon_bootstrap_result_t *result,
    bool report_lifecycle) {
    cbm_daemon_bootstrap_status_t status = cbm_daemon_bootstrap_execute(config, result);
    if (status != CBM_DAEMON_BOOTSTRAP_CONFLICT) {
        return status;
    }
    cbm_daemon_runtime_status_t active;
    bool active_known = cbm_daemon_runtime_request_status(config->endpoint, config->identity,
                                                          MAIN_CONNECT_TIMEOUT_MS, &active);
    if (!active_known || !active.permanent ||
        !main_semver_newer(config->identity->semantic_version, active.semantic_version)) {
        main_conflict_remedy_probe(config->endpoint, config->identity,
                                   active_known ? &active : NULL, result->remedy,
                                   sizeof(result->remedy));
        return status;
    }
    cbm_version_cohort_manager_t *manager = cbm_version_cohort_manager_new(config->endpoint);
    cbm_daemon_bootstrap_config_t upgrade_config = *config;
    main_upgrade_quiesce_t upgrade = {.config = &upgrade_config};
    cbm_version_cohort_lease_t *lease = NULL;
    cbm_version_cohort_quiesce_result_t quiesce = CBM_VERSION_COHORT_QUIESCE_NOT_NEEDED;
    cbm_version_cohort_status_t reserved =
        manager ? cbm_version_cohort_reserve_for_mutation_cache(
                      manager, config->identity->cache_fingerprint,
                      main_deadline_after(MAIN_CLIENT_STARTUP_TIMEOUT_MS),
                      main_upgrade_request_quiescence, &upgrade, &quiesce, &lease)
                : CBM_VERSION_COHORT_IO;
    bool acquired = reserved == CBM_VERSION_COHORT_OK && lease != NULL;
    cbm_daemon_runtime_status_t current = {0};
    bool still_running =
        acquired && !upgrade.invoked &&
        (cbm_daemon_runtime_request_status(config->endpoint, config->identity,
                                           MAIN_CONNECT_TIMEOUT_MS, &current) ||
         current.muted_endpoint_holder_pid != 0 || current.unconfirmed_endpoint_holder_pid != 0);
    bool released = main_version_cohort_close(&lease, &manager);
    if (!acquired || !released) {
        if (reserved == CBM_VERSION_COHORT_CONFLICT) {
            (void)fprintf(stderr, "codebase-memory-cli: the older daemon serves a different "
                                  "cache and was left running\n");
        } else if (reserved == CBM_VERSION_COHORT_UNSAFE) {
            (void)fprintf(stderr, "codebase-memory-cli: the older daemon cache identity could "
                                  "not be confirmed; it was left running\n");
        } else {
            (void)fprintf(stderr,
                          "codebase-memory-cli: the older daemon was left running because its "
                          "cohort remained busy or unconfirmed\n");
        }
        return status;
    }
    if (still_running) {
        (void)fprintf(stderr,
                      "codebase-memory-cli: the active daemon has no confirmed cohort identity "
                      "and was left running\n");
        return status;
    }
    if (report_lifecycle) {
        (void)fprintf(stderr,
                      "codebase-memory-cli: retired the active permanent daemon (%s, pid %lu) "
                      "for this newer build (%s)\n",
                      active.semantic_version, (unsigned long)active.daemon_pid,
                      config->identity->semantic_version);
    }
    status = cbm_daemon_bootstrap_execute(config, result);
    if (status == CBM_DAEMON_BOOTSTRAP_CONFLICT) {
        main_conflict_remedy_probe(config->endpoint, config->identity, NULL, result->remedy,
                                   sizeof(result->remedy));
    }
    return status;
}

/* One-shot CLI commands execute through the shared daemon through the neutral
 * operation request path; hooks use their own narrow request type: an active daemon (any starter)
 * is recycled, an absent one is spawned for this command — with a hint that `daemon start` removes
 * that per-command cost. Only supervised index workers stay in-process. */
static char *main_local_cli_daemon_execute(const char *tool_name, const char *args_json,
                                           bool *is_error_out, bool quiet_requested) {
    if (is_error_out) {
        *is_error_out = false;
    }
    cbm_daemon_ipc_endpoint_t *endpoint = main_daemon_endpoint_new();
    char executable_path[MAIN_PATH_CAP] = {0};
    cbm_daemon_build_identity_t identity;
    bool prepared =
        endpoint &&
        cbm_http_server_resolve_binary_path(NULL, executable_path, sizeof(executable_path)) &&
        main_build_identity(&identity) == MAIN_BUILD_IDENTITY_OK;
    if (!prepared) {
        (void)fprintf(stderr, "error: daemon-backed CLI coordination could not be prepared\n");
        cbm_daemon_ipc_endpoint_free(endpoint);
        return NULL;
    }
    cbm_daemon_bootstrap_config_t config = {
        .role = CBM_DAEMON_PROCESS_BOOTSTRAP_CLIENT,
        .endpoint = endpoint,
        .identity = &identity,
        .executable_path = executable_path,
        .connect_timeout_ms = MAIN_CONNECT_TIMEOUT_MS,
        .startup_timeout_ms = main_startup_timeout_ms(),
    };
    cbm_daemon_bootstrap_result_t bootstrap;
    cbm_daemon_bootstrap_status_t status =
        main_client_bootstrap_with_upgrade(&config, &bootstrap, !quiet_requested);
    cbm_daemon_ipc_endpoint_free(endpoint);
    if (status != CBM_DAEMON_BOOTSTRAP_CONNECTED || !bootstrap.client) {
        (void)fprintf(stderr, "error: %s\n",
                      bootstrap.message[0] ? bootstrap.message
                                           : "no CBM daemon connection for CLI execution");
        if (bootstrap.remedy[0]) {
            (void)fprintf(stderr, "hint: %s\n", bootstrap.remedy);
        }
        return NULL;
    }
    if (bootstrap.daemon_spawned && cbm_log_get_level() <= CBM_LOG_INFO) {
        /* Routine cold-start advice is informational. Default one-shot CLI
         * output stays pipe-clean; `cli --verbose ...` (or CBM_LOG_LEVEL=info)
         * opts into this detail. It is advice for a person, so it is a plain
         * stderr line rather than a structured record whose value escaping
         * would turn `daemon start` into `daemon_start`. */
        (void)fprintf(stderr, "hint: this command started a temporary CBM daemon. "
                              "`codebase-memory-cli daemon start` keeps one warm and removes this "
                              "startup cost from every CLI command.\n");
    }
    char session_root[MAIN_PATH_CAP];
    char allowed_root[MAIN_PATH_CAP];
    const char *allowed_root_ptr = NULL;
    char *result = NULL;
    uint8_t *response = NULL;
    uint32_t response_length = 0;
    bool context_ok = main_session_context(NULL, session_root, allowed_root, &allowed_root_ptr) &&
                      main_set_client_context(bootstrap.client, session_root, NULL, NULL,
                                              MAIN_CONNECT_TIMEOUT_MS);
    bool operation_error = false;
    if (context_ok &&
        cbm_daemon_application_client_operation_result(
            bootstrap.client, tool_name, args_json, &response, &response_length, &operation_error,
            MAIN_REQUEST_TIMEOUT_MS) == CBM_DAEMON_RUNTIME_APPLICATION_OK &&
        response && response_length > 0) {
        result = malloc((size_t)response_length + 1U);
        if (result) {
            memcpy(result, response, response_length);
            result[response_length] = '\0';
            if (is_error_out) {
                *is_error_out = operation_error;
            }
        }
    }
    free(response);
    (void)cbm_daemon_runtime_client_close(bootstrap.client, MAIN_CLOSE_TIMEOUT_MS);
    if (!result) {
        (void)fprintf(stderr, "error: daemon-backed CLI execution failed\n");
    }
    cbm_daemon_ipc_endpoint_free(endpoint);
    return result;
}

static char *main_hook_cwd(const char *input_json) {
    if (!input_json) {
        return NULL;
    }
    yyjson_doc *document = yyjson_read(input_json, strlen(input_json), 0);
    yyjson_val *root = document ? yyjson_doc_get_root(document) : NULL;
    yyjson_val *cwd_value = yyjson_is_obj(root) ? yyjson_obj_get(root, "cwd") : NULL;
    const char *cwd = yyjson_is_str(cwd_value) ? yyjson_get_str(cwd_value) : NULL;
    char *copy = NULL;
    if (cwd && cbm_hook_path_is_abs(cwd)) {
        size_t length = strlen(cwd);
        copy = malloc(length + 1U);
        if (copy) {
            memcpy(copy, cwd, length + 1U);
        }
    }
    if (document) {
        yyjson_doc_free(document);
    }
    return copy;
}

/* Hooks never spawn a daemon (a cold spawn livelocks against the fail-open
 * budget), so augmentation is absent until a daemon is already running. That state must be VISIBLE,
 * not silent — but a notice per tool call would nag, so a cache-scoped marker rate-limits it. */
static bool main_hook_absent_notice_due(void) {
    const char *cache_dir = cbm_resolve_cache_dir();
    if (!cache_dir) {
        return false;
    }
    char marker[MAIN_PATH_CAP];
    int written = snprintf(marker, sizeof(marker), "%s/.hook-daemon-absent-notice", cache_dir);
    if (written <= 0 || (size_t)written >= sizeof(marker)) {
        return false;
    }
    uint64_t now_seconds = cbm_now_ms() / 1000U;
    uint64_t stamp_seconds = 0;
    FILE *stamp = cbm_fopen(marker, "r");
    if (stamp) {
        char text[32] = {0};
        if (fgets(text, sizeof(text), stamp)) {
            stamp_seconds = strtoull(text, NULL, 10);
        }
        (void)fclose(stamp);
    }
    if (stamp_seconds != 0 && now_seconds >= stamp_seconds &&
        now_seconds - stamp_seconds < MAIN_HOOK_NOTICE_INTERVAL_SECONDS) {
        return false;
    }
    FILE *update = cbm_fopen(marker, "w");
    if (update) {
        (void)fprintf(update, "%llu\n", (unsigned long long)now_seconds);
        (void)fclose(update);
    }
    return true;
}

#ifdef CBM_ENABLE_TEST_SEAMS
/* #2683 test seam: at exit a hook client writes how many executable-image
 * bytes it hashed and whether a daemon admitted it, so a process-level test
 * asserts the work count instead of timing the hook. */
static bool main_hook_admitted_seam;
static void main_hook_report_image_work(void) {
    char path[MAIN_PATH_CAP] = {0};
    if (!cbm_safe_getenv("CBM_TEST_HOOK_IMAGE_WORK_FILE", path, sizeof(path), NULL) || !path[0]) {
        return;
    }
    FILE *report = cbm_fopen(path, "wb");
    if (report) {
        (void)fprintf(report, "bytes=%llu admitted=%d\n",
                      (unsigned long long)cbm_daemon_image_bytes_hashed_for_testing(),
                      main_hook_admitted_seam ? 1 : 0);
        (void)fclose(report);
    }
}

/* #2683 test seam: a process test makes this daemon answer a hook's
 * HELLO_UNPROVEN as if the image were unverifiable, different, or slow to
 * prove, so the hook's fallback and notices run against a real daemon. */
static void main_daemon_apply_unproven_seam(void) {
    char mode[32] = {0};
    const char *value =
        cbm_safe_getenv("CBM_TEST_DAEMON_UNPROVEN_PEER_IMAGE", mode, sizeof(mode), NULL);
    if (!value) {
        return;
    }
    if (strcmp(value, "unverifiable") == 0) {
        cbm_daemon_runtime_force_unproven_peer_image_for_testing(
            CBM_DAEMON_RUNTIME_UNPROVEN_SEAM_UNVERIFIABLE);
    } else if (strcmp(value, "mismatch") == 0) {
        cbm_daemon_runtime_force_unproven_peer_image_for_testing(
            CBM_DAEMON_RUNTIME_UNPROVEN_SEAM_MISMATCH);
    } else if (strcmp(value, "slow") == 0) {
        cbm_daemon_runtime_force_unproven_peer_image_for_testing(
            CBM_DAEMON_RUNTIME_UNPROVEN_SEAM_SLOW);
    }
}
#endif

static void main_hook_report_absent_daemon(const char *hook_dialect) {
    if (!main_hook_absent_notice_due()) {
        return;
    }
    (void)fprintf(stderr, "codebase-memory-cli: no CBM daemon is running, so graph "
                          "augmentation is skipped. Run `codebase-memory-cli daemon start` "
                          "to enable it.\n");
    const char *notice = cbm_hook_admission_notice(CBM_HOOK_ADMISSION_DAEMON_ABSENT, hook_dialect);
    if (notice) {
        (void)fputs(notice, stdout);
        (void)fflush(stdout);
    }
}

/* #2683: a daemon that answered the HELLO, or holds the endpoint and went
 * quiet, is running, so "no CBM daemon is running" would send the user after
 * the wrong fix. The usual cause is a hook image the daemon could not prove
 * within the connect budget: a file other than the daemon's own image (a
 * second install path or copy) is hashed in full on first contact. */
static void main_hook_report_unadmitted_daemon(const char *hook_dialect,
                                               const cbm_daemon_runtime_connect_result_t *connect) {
    if (connect->muted_endpoint_holder_pid != 0) {
        (void)fprintf(stderr,
                      "codebase-memory-cli: the CBM daemon (pid %llu) did not admit this hook "
                      "within %u ms\n",
                      (unsigned long long)connect->muted_endpoint_holder_pid,
                      (unsigned)MAIN_HOOK_CONNECT_TIMEOUT_MS);
    } else {
        (void)fprintf(stderr, "codebase-memory-cli: the CBM daemon did not admit this hook: %s\n",
                      connect->message[0] ? connect->message : "no reason given");
    }
    if (!main_hook_absent_notice_due()) {
        return;
    }
    const char *notice =
        cbm_hook_admission_notice(CBM_HOOK_ADMISSION_DAEMON_UNADMITTED, hook_dialect);
    if (notice) {
        (void)fputs(notice, stdout);
        (void)fflush(stdout);
    }
}

/* #1388: a version-conflicted daemon is an actionable broken state, unlike a
 * merely absent one - and stdout is the only hook channel Claude Code
 * surfaces, so stderr-only reporting reads as eternal silence in-session.
 * Emit a throttled systemMessage with restart guidance (the misleading
 * "no daemon is running" text pointed at `daemon start`, which cannot heal a
 * build conflict). */
static void main_hook_report_conflicted_daemon(const char *hook_dialect) {
    if (hook_dialect || !main_hook_absent_notice_due()) {
        return;
    }
    const char *notice = cbm_hook_admission_notice(CBM_HOOK_ADMISSION_BUILD_CONFLICT, hook_dialect);
    if (notice) {
        (void)fputs(notice, stdout);
        (void)fflush(stdout);
    }
}

static int main_run_hook_frontend(cbm_daemon_runtime_client_t *client, const char *hook_event,
                                  const char *hook_dialect) {
    char *input = cbm_hook_augment_read_stdin();
    if (!input) {
        return 0;
    }
    char *hook_cwd = main_hook_cwd(input);
    bool context_set = main_set_client_context(client, hook_cwd, hook_event, hook_dialect,
                                               MAIN_HOOK_CONNECT_TIMEOUT_MS);
    free(hook_cwd);
    if (!context_set) {
        free(input);
        return 0;
    }
    uint8_t *response = NULL;
    uint32_t response_length = 0;
    cbm_daemon_runtime_application_status_t status = cbm_daemon_application_client_hook_augment(
        client, input, &response, &response_length, MAIN_HOOK_REQUEST_TIMEOUT_MS);
    free(input);
    if (status == CBM_DAEMON_RUNTIME_APPLICATION_OK && response && response_length > 0) {
        (void)fwrite(response, 1, response_length, stdout);
        (void)fflush(stdout);
    }
    free(response);
    return 0; /* hooks always fail open */
}

static bool main_hook_options(int argc, char **argv, const char **event_out,
                              const char **dialect_out) {
    if (!argv || !event_out || !dialect_out) {
        return false;
    }
    *event_out = NULL;
    *dialect_out = NULL;
    int hook_index = -1;
    for (int index = 1; index < argc; index++) {
        if (argv[index] && strcmp(argv[index], "hook-augment") == 0) {
            hook_index = index;
            break;
        }
    }
    if (hook_index < 0) {
        return false;
    }
    for (int index = hook_index + 1; index < argc; index++) {
        if (strcmp(argv[index], "--event") == 0 && index + 1 < argc) {
            *event_out = argv[++index];
        } else if (strcmp(argv[index], "--dialect") == 0 && index + 1 < argc) {
            *dialect_out = argv[++index];
        } else {
            return false;
        }
    }
    return cbm_hook_augment_invocation_supported(*event_out, *dialect_out);
}

enum {
    MAIN_DAEMON_CTL_PROBE_TIMEOUT_MS = 3000,
    MAIN_DAEMON_CTL_STOP_TIMEOUT_MS = 10000,
    MAIN_DAEMON_CTL_START_TIMEOUT_MS = 30000,
    MAIN_DAEMON_CTL_UI_READY_TIMEOUT_MS = 30000,
    MAIN_DAEMON_CTL_UI_PROBE_TIMEOUT_MS = 250,
    MAIN_DAEMON_CTL_UI_PROBE_INTERVAL_US = 50000,
    MAIN_DAEMON_CTL_UI_RESPONSE_CAP = 4096,
};

static void main_daemon_ctl_print_clients(const uint32_t *pids, uint8_t count, uint16_t committed) {
    printf("  committed clients: %u\n", (unsigned)committed);
    for (uint8_t index = 0; index < count; index++) {
        printf("    - pid %lu\n", (unsigned long)pids[index]);
    }
    if (committed > count) {
        printf("    - (%u more not listed)\n", (unsigned)(committed - count));
    }
}

static void main_daemon_ctl_print_status_json(bool active,
                                              const cbm_daemon_runtime_status_t *status) {
    if (!active) {
        const char *state = status->unconfirmed_endpoint_holder_pid != 0 ? "unconfirmed"
                            : status->muted_endpoint_holder_pid != 0     ? "not_responding"
                                                                         : "not_running";
        uint64_t holder = status->unconfirmed_endpoint_holder_pid != 0
                              ? status->unconfirmed_endpoint_holder_pid
                              : status->muted_endpoint_holder_pid;
        printf("{\"active\":false,\"status\":\"%s\",\"endpoint_holder_pid\":%llu}\n", state,
               (unsigned long long)holder);
        return;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
    if (!root) {
        if (doc) {
            yyjson_mut_doc_free(doc);
        }
        (void)fprintf(stderr, "error: could not allocate status JSON\n");
        return;
    }
    yyjson_mut_doc_set_root(doc, root);
    bool ok = true;
    ok = ok && yyjson_mut_obj_add_bool(doc, root, "active", true);
    ok = ok && yyjson_mut_obj_add_str(doc, root, "status", "active");
    ok = ok && yyjson_mut_obj_add_bool(doc, root, "permanent", status->permanent);
    ok = ok && yyjson_mut_obj_add_uint(doc, root, "pid", (unsigned long)status->daemon_pid);
    ok = ok && yyjson_mut_obj_add_uint(doc, root, "clients", (unsigned)status->client_count);
    ok = ok && yyjson_mut_obj_add_uint(doc, root, "committed_clients",
                                       (unsigned)status->committed_clients);
    ok = ok && yyjson_mut_obj_add_bool(doc, root, "stopping", status->stopping);
    ok = ok && yyjson_mut_obj_add_strcpy(doc, root, "version", status->semantic_version);
    ok = ok && yyjson_mut_obj_add_strcpy(doc, root, "build", status->build_fingerprint);
    if (!ok) {
        yyjson_mut_doc_free(doc);
        (void)fprintf(stderr, "error: could not build status JSON\n");
        return;
    }
    char *json = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    if (!json) {
        (void)fprintf(stderr, "error: could not serialize status JSON\n");
        return;
    }
    printf("%s\n", json);
    free(json);
}

#ifdef _WIN32
typedef SOCKET main_daemon_ctl_socket_t;
#define MAIN_DAEMON_CTL_BAD_SOCKET INVALID_SOCKET
#define main_daemon_ctl_socket_close closesocket
#else
typedef int main_daemon_ctl_socket_t;
#define MAIN_DAEMON_CTL_BAD_SOCKET (-1)
#define main_daemon_ctl_socket_close close
#endif

#ifdef _WIN32
static bool main_daemon_ctl_socket_runtime_ready(void) {
    /* main is single-threaded along this path. As in the HTTP listener, keep
     * Winsock initialized for the short remaining lifetime of this process. */
    static bool attempted = false;
    static bool ready = false;
    if (!attempted) {
        attempted = true;
        WSADATA winsock;
        ready = WSAStartup(MAKEWORD(2, 2), &winsock) == 0;
    }
    return ready;
}
#endif

static bool main_daemon_ctl_socket_set_nonblocking(main_daemon_ctl_socket_t socket_handle) {
#ifdef _WIN32
    u_long enabled = 1;
    return ioctlsocket(socket_handle, FIONBIO, &enabled) == 0;
#else
    int flags = fcntl(socket_handle, F_GETFL, 0);
    return flags >= 0 && fcntl(socket_handle, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

static bool main_daemon_ctl_socket_would_block(void) {
#ifdef _WIN32
    int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS || error == WSAEALREADY ||
           error == WSAEINTR;
#else
    return errno == EINPROGRESS || errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

/* 1 = requested readiness, 0 = timeout/interruption, -1 = socket error. */
static int main_daemon_ctl_socket_wait(main_daemon_ctl_socket_t socket_handle, bool writing,
                                       int timeout_ms) {
#ifdef _WIN32
    fd_set ready;
    fd_set errors;
    FD_ZERO(&ready);
    FD_ZERO(&errors);
    FD_SET(socket_handle, &ready);
    FD_SET(socket_handle, &errors);
    struct timeval timeout = {
        .tv_sec = timeout_ms / 1000,
        .tv_usec = (timeout_ms % 1000) * 1000,
    };
    int result = select(0, writing ? NULL : &ready, writing ? &ready : NULL, &errors, &timeout);
    if (result <= 0) {
        return result < 0 ? -1 : 0;
    }
    return FD_ISSET(socket_handle, &errors) ? -1 : 1;
#else
    struct pollfd descriptor = {
        .fd = socket_handle,
        .events = writing ? POLLOUT : POLLIN,
        .revents = 0,
    };
    int result = poll(&descriptor, 1, timeout_ms);
    if (result < 0) {
        return errno == EINTR ? 0 : -1;
    }
    if (result == 0) {
        return 0;
    }
    return (descriptor.revents & descriptor.events) != 0 ? 1 : -1;
#endif
}

static int main_daemon_ctl_socket_remaining_ms(uint64_t deadline_ms) {
    uint64_t now_ms = cbm_now_ms();
    if (now_ms >= deadline_ms) {
        return 0;
    }
    uint64_t remaining = deadline_ms - now_ms;
    return remaining > (uint64_t)INT_MAX ? INT_MAX : (int)remaining;
}

static bool main_daemon_ctl_socket_connected(main_daemon_ctl_socket_t socket_handle, int port,
                                             uint64_t deadline_ms) {
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons((unsigned short)port);
    address.sin_addr.s_addr = htonl(0x7F000001U);
    if (connect(socket_handle, (const struct sockaddr *)&address, sizeof(address)) == 0) {
        return true;
    }
    if (!main_daemon_ctl_socket_would_block()) {
        return false;
    }
    int remaining = main_daemon_ctl_socket_remaining_ms(deadline_ms);
    if (remaining <= 0 || main_daemon_ctl_socket_wait(socket_handle, true, remaining) != 1) {
        return false;
    }
    int socket_error = 0;
#ifdef _WIN32
    int socket_error_size = (int)sizeof(socket_error);
    return getsockopt(socket_handle, SOL_SOCKET, SO_ERROR, (char *)&socket_error,
                      &socket_error_size) == 0 &&
           socket_error == 0;
#else
    socklen_t socket_error_size = sizeof(socket_error);
    return getsockopt(socket_handle, SOL_SOCKET, SO_ERROR, &socket_error, &socket_error_size) ==
               0 &&
           socket_error == 0;
#endif
}

static int main_daemon_ctl_socket_send(main_daemon_ctl_socket_t socket_handle, const char *data,
                                       size_t length) {
#ifdef _WIN32
    return send(socket_handle, data, (int)length, 0);
#else
#ifdef MSG_NOSIGNAL
    return (int)send(socket_handle, data, length, MSG_NOSIGNAL);
#else
    return (int)send(socket_handle, data, length, 0);
#endif
#endif
}

static int main_daemon_ctl_socket_receive(main_daemon_ctl_socket_t socket_handle, char *data,
                                          size_t capacity) {
#ifdef _WIN32
    return recv(socket_handle, data, (int)capacity, 0);
#else
    return (int)recv(socket_handle, data, capacity, 0);
#endif
}

typedef struct {
    char challenge_hex[CBM_SHA256_HEX_LEN + 1U];
    char proof_hex[CBM_SHA256_HEX_LEN + 1U];
} main_daemon_ctl_ui_readiness_t;

static void main_daemon_ctl_hex_encode(const uint8_t bytes[CBM_SHA256_DIGEST_LEN],
                                       char out[CBM_SHA256_HEX_LEN + 1U]) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < CBM_SHA256_DIGEST_LEN; i++) {
        out[i * 2U] = hex[bytes[i] >> 4];
        out[i * 2U + 1U] = hex[bytes[i] & 0x0fU];
    }
    out[CBM_SHA256_HEX_LEN] = '\0';
}

static bool main_daemon_ctl_ui_readiness_prepare(cbm_daemon_runtime_client_t *client,
                                                 main_daemon_ctl_ui_readiness_t *readiness) {
    uint8_t challenge[CBM_SHA256_DIGEST_LEN] = {0};
    uint8_t proof[CBM_SHA256_DIGEST_LEN] = {0};
    if (!client || !readiness) {
        return false;
    }
    cbm_secure_zero(readiness, sizeof(*readiness));
    bool prepared = cbm_secure_random(challenge, sizeof(challenge)) &&
                    cbm_daemon_application_client_ui_readiness_proof(client, challenge, proof,
                                                                     MAIN_CONNECT_TIMEOUT_MS) ==
                        CBM_DAEMON_RUNTIME_APPLICATION_OK;
    if (prepared) {
        main_daemon_ctl_hex_encode(challenge, readiness->challenge_hex);
        main_daemon_ctl_hex_encode(proof, readiness->proof_hex);
    }
    cbm_secure_zero(challenge, sizeof(challenge));
    cbm_secure_zero(proof, sizeof(proof));
    return prepared;
}

static bool main_daemon_ctl_constant_time_equal(const char *left, const char *right,
                                                size_t length) {
    unsigned char difference = 0;
    for (size_t index = 0; index < length; index++) {
        difference |= (unsigned char)left[index] ^ (unsigned char)right[index];
    }
    return difference == 0;
}

/* Bind HTTP readiness to the exact daemon generation already authenticated by
 * local IPC. The public challenge is safe to expose; a foreign listener cannot
 * compute the expected HMAC because the generation secret never leaves the
 * daemon's application and HTTP server instances. */
static bool main_daemon_ctl_ui_endpoint_ready(int port,
                                              const main_daemon_ctl_ui_readiness_t *readiness,
                                              uint32_t timeout_ms) {
    if (port <= 0 || port >= MAIN_MAX_PORT || !readiness || timeout_ms == 0) {
        return false;
    }
#ifdef _WIN32
    if (!main_daemon_ctl_socket_runtime_ready()) {
        return false;
    }
#endif
    main_daemon_ctl_socket_t socket_handle = socket(AF_INET, SOCK_STREAM, 0);
    if (socket_handle == MAIN_DAEMON_CTL_BAD_SOCKET ||
        !main_daemon_ctl_socket_set_nonblocking(socket_handle)) {
        if (socket_handle != MAIN_DAEMON_CTL_BAD_SOCKET) {
            (void)main_daemon_ctl_socket_close(socket_handle);
        }
        return false;
    }
#if !defined(_WIN32) && defined(SO_NOSIGPIPE)
    int no_sigpipe = 1;
    (void)setsockopt(socket_handle, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif

    uint64_t deadline_ms = main_deadline_after(timeout_ms);
    bool ready = main_daemon_ctl_socket_connected(socket_handle, port, deadline_ms);
    char request[384];
    int request_length = snprintf(request, sizeof(request),
                                  "GET /__cbm/ui-readiness?challenge=%s HTTP/1.1\r\n"
                                  "Host: 127.0.0.1:%d\r\nAccept: text/plain\r\n"
                                  "Connection: close\r\n\r\n",
                                  readiness->challenge_hex, port);
    if (request_length <= 0 || request_length >= (int)sizeof(request)) {
        ready = false;
    }
    size_t sent = 0;
    while (ready && sent < (size_t)request_length) {
        int remaining = main_daemon_ctl_socket_remaining_ms(deadline_ms);
        if (remaining <= 0 || main_daemon_ctl_socket_wait(socket_handle, true, remaining) != 1) {
            ready = false;
            break;
        }
        int count = main_daemon_ctl_socket_send(socket_handle, request + sent,
                                                (size_t)request_length - sent);
        if (count > 0) {
            sent += (size_t)count;
        } else if (count == 0 || !main_daemon_ctl_socket_would_block()) {
            ready = false;
        }
    }

    char response[MAIN_DAEMON_CTL_UI_RESPONSE_CAP] = {0};
    size_t received = 0;
    while (ready && received + 1U < sizeof(response)) {
        int remaining = main_daemon_ctl_socket_remaining_ms(deadline_ms);
        if (remaining <= 0 || main_daemon_ctl_socket_wait(socket_handle, false, remaining) != 1) {
            ready = false;
            break;
        }
        int count = main_daemon_ctl_socket_receive(socket_handle, response + received,
                                                   sizeof(response) - received - 1U);
        if (count > 0) {
            received += (size_t)count;
            response[received] = '\0';
        } else if (count == 0 || !main_daemon_ctl_socket_would_block()) {
            break;
        }
    }
    if (received + 1U >= sizeof(response)) {
        response[sizeof(response) - 1U] = '\0';
    }
    char *body = strstr(response, "\r\n\r\n");
    body = body ? body + 4 : NULL;
    ready = ready && received > 0U && strncmp(response, "HTTP/1.1 200 ", 13) == 0 &&
            strstr(response, "\r\nContent-Type: text/plain; charset=utf-8\r\n") != NULL &&
            strstr(response, "\r\nCache-Control: no-store\r\n") != NULL && body &&
            strlen(body) == CBM_SHA256_HEX_LEN &&
            main_daemon_ctl_constant_time_equal(body, readiness->proof_hex, CBM_SHA256_HEX_LEN);
    (void)main_daemon_ctl_socket_close(socket_handle);
    return ready;
}

static uint32_t main_daemon_ctl_ui_ready_timeout_ms(void) {
#ifdef CBM_ENABLE_TEST_SEAMS
    char timeout_text[32];
    const char *configured = cbm_safe_getenv("CBM_TEST_DAEMON_UI_READY_TIMEOUT_MS", timeout_text,
                                             sizeof(timeout_text), NULL);
    if (configured) {
        char *end = NULL;
        errno = 0;
        unsigned long parsed = strtoul(configured, &end, 10);
        if (errno == 0 && end && *end == '\0' && parsed >= 50UL &&
            parsed <= MAIN_DAEMON_CTL_UI_READY_TIMEOUT_MS) {
            return (uint32_t)parsed;
        }
    }
#endif
    return MAIN_DAEMON_CTL_UI_READY_TIMEOUT_MS;
}

static bool main_daemon_ctl_wait_for_ui(int port, const main_daemon_ctl_ui_readiness_t *readiness,
                                        uint32_t timeout_ms) {
    uint64_t deadline_ms = main_deadline_after(timeout_ms);
    for (;;) {
        uint64_t now_ms = cbm_now_ms();
        if (now_ms >= deadline_ms) {
            return false;
        }
        uint64_t remaining = deadline_ms - now_ms;
        uint32_t attempt_ms = remaining > MAIN_DAEMON_CTL_UI_PROBE_TIMEOUT_MS
                                  ? MAIN_DAEMON_CTL_UI_PROBE_TIMEOUT_MS
                                  : (uint32_t)remaining;
        if (main_daemon_ctl_ui_endpoint_ready(port, readiness, attempt_ms)) {
            return true;
        }
        if (cbm_now_ms() >= deadline_ms) {
            return false;
        }
        cbm_usleep(MAIN_DAEMON_CTL_UI_PROBE_INTERVAL_US);
    }
}

static int main_daemon_ctl_finish_ui_open(cbm_daemon_runtime_client_t **client_io, int port,
                                          bool open_browser);

static void main_daemon_ctl_print_ui_configuration(void) {
    if (!(CBM_EMBEDDED_FILE_COUNT > 0)) {
        return;
    }
    cbm_ui_config_t ui_config;
    cbm_ui_config_load(&ui_config);
    if (ui_config.ui_enabled) {
        printf("  ui: configured at http://127.0.0.1:%d (readiness not checked; "
               "`daemon start --open` verifies it)\n",
               ui_config.ui_port);
    } else {
        printf("  ui: disabled (enable with `config set ui_enabled true`)\n");
    }
}

static void main_daemon_ctl_open_browser(int port) {
    char url[64];
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%d", port);
#ifdef CBM_ENABLE_TEST_SEAMS
    char marker_path[MAIN_PATH_CAP];
    if (cbm_safe_getenv("CBM_TEST_DAEMON_OPEN_MARKER", marker_path, sizeof(marker_path), NULL)) {
        FILE *marker = cbm_fopen(marker_path, "wb");
        bool opened = marker && fwrite(url, 1, strlen(url), marker) == strlen(url);
        if (marker && fclose(marker) != 0) {
            opened = false;
        }
        if (!opened) {
            (void)fprintf(stderr, "hint: could not record the test browser request\n");
        }
        return;
    }
#endif
#if defined(_WIN32)
    /* ShellExecuteW resolves the http protocol association directly — no
     * command shell interprets the argument. Values > 32 signal success. */
    wchar_t *wide_url = cbm_utf8_to_wide(url);
    bool opened =
        wide_url && (INT_PTR)ShellExecuteW(NULL, L"open", wide_url, NULL, NULL, SW_SHOWNORMAL) > 32;
    free(wide_url);
#elif defined(__APPLE__)
    const char *open_argv[] = {"open", url, NULL};
    bool opened = cbm_exec_no_shell(open_argv) == 0;
#else
    const char *open_argv[] = {"xdg-open", url, NULL};
    bool opened = cbm_exec_no_shell(open_argv) == 0;
#endif
    if (!opened) {
        (void)fprintf(stderr, "hint: could not open a browser automatically; visit %s\n", url);
    }
}

/* Ask the daemon to enable the UI on `port`; true when it accepted.
 *
 * The seam below forces the refusal that the caller must survive. Reproducing it
 * for real needs a machine loaded enough to miss a bounded handshake, which is
 * not a state a test can ask for; it is COMPILED OUT of ordinary builds (see
 * TEST_SEAMS in Makefile.cbm). */
static bool main_daemon_ctl_apply_ui_config(cbm_daemon_runtime_client_t *client,
                                            uint8_t update_mask, int port, uint32_t timeout_ms) {
#ifdef CBM_ENABLE_TEST_SEAMS
    char forced[8];
    if (cbm_safe_getenv("CBM_TEST_DAEMON_UI_CONFIG_REFUSED", forced, sizeof(forced), NULL) &&
        forced[0] == '1') {
        return false;
    }
#endif
    return cbm_daemon_application_client_set_ui_config(
               client, update_mask, true, port, timeout_ms) == CBM_DAEMON_RUNTIME_APPLICATION_OK;
}

static int main_daemon_ctl_finish_ui_open(cbm_daemon_runtime_client_t **client_io, int port,
                                          bool open_browser) {
    if (!open_browser) {
        printf("  ui: warming asynchronously on configured port %d\n", port);
        return EXIT_SUCCESS;
    }
    main_daemon_ctl_ui_readiness_t readiness = {0};
    cbm_daemon_runtime_client_t *client = client_io ? *client_io : NULL;
    if (!main_daemon_ctl_ui_readiness_prepare(client, &readiness)) {
        (void)fprintf(stderr,
                      "error: the active daemon generation could not provide an authenticated "
                      "UI readiness proof; browser was not opened\n");
        return EXIT_FAILURE;
    }
    /* The generation-bound proof is self-contained.  Do not retain the
     * application client while polling HTTP: the daemon deliberately serves
     * one application connection at a time, so an idle retained client would
     * make `daemon status` and other control probes wait for the whole UI
     * deadline.  EOF/disconnect cannot weaken the HMAC proof we already hold. */
    if (client_io && *client_io) {
        cbm_daemon_runtime_client_t *owned_client = *client_io;
        *client_io = NULL;
        (void)cbm_daemon_runtime_client_close(owned_client, MAIN_CLOSE_TIMEOUT_MS);
    }
    uint32_t timeout_ms = main_daemon_ctl_ui_ready_timeout_ms();
    bool ready = main_daemon_ctl_wait_for_ui(port, &readiness, timeout_ms);
    cbm_secure_zero(&readiness, sizeof(readiness));
    if (!ready) {
        (void)fprintf(stderr,
                      "error: UI endpoint did not become ready within %u ms; browser was not "
                      "opened\n",
                      timeout_ms);
        (void)fprintf(stderr,
                      "hint: check the daemon log, and if port %d is in use "
                      "retry with --port=N\n",
                      port);
        return EXIT_FAILURE;
    }
    printf("  ui: http://127.0.0.1:%d\n", port);
    main_daemon_ctl_open_browser(port);
    return EXIT_SUCCESS;
}

static int main_run_daemon_ctl(int argc, char **argv, const cbm_daemon_ipc_endpoint_t *endpoint,
                               const cbm_daemon_build_identity_t *identity,
                               const char *executable_path) {
    const char *subcommand = NULL;
    bool open_browser = false;
    bool json_output = false;
    int requested_port = 0;
    bool arguments_valid = true;
    for (int index = 1; index < argc; index++) {
        if (strcmp(argv[index], "daemon") == 0) {
            continue;
        }
        if (strcmp(argv[index], "start") == 0 || strcmp(argv[index], "stop") == 0 ||
            strcmp(argv[index], "status") == 0) {
            subcommand = argv[index];
        } else if (strcmp(argv[index], "--open") == 0) {
            open_browser = true;
        } else if (strcmp(argv[index], "--json") == 0) {
            json_output = true;
        } else if (strncmp(argv[index], "--port=", 7) == 0) {
            requested_port = atoi(argv[index] + 7);
            if (requested_port <= 0 || requested_port >= MAIN_MAX_PORT) {
                (void)fprintf(stderr, "error: --port requires a value between 1 and 65535\n");
                return EXIT_FAILURE;
            }
        } else {
            (void)fprintf(stderr, "error: unknown daemon option: %s\n", argv[index]);
            arguments_valid = false;
            break;
        }
    }
    if (!arguments_valid || !subcommand) {
        (void)fprintf(stderr, "usage: codebase-memory-cli daemon start [--open] [--port=N] | "
                              "stop | status [--json]\n");
        return EXIT_FAILURE;
    }

    cbm_daemon_runtime_status_t status;
    bool active = cbm_daemon_runtime_request_status(endpoint, identity,
                                                    MAIN_DAEMON_CTL_PROBE_TIMEOUT_MS, &status);

    if (strcmp(subcommand, "status") == 0) {
        if (!active) {
            if (json_output) {
                main_daemon_ctl_print_status_json(false, &status);
                return EXIT_FAILURE;
            }
            if (status.unconfirmed_endpoint_holder_pid != 0) {
                printf("daemon: probe deadline exhausted (endpoint held by pid %llu)\n",
                       (unsigned long long)status.unconfirmed_endpoint_holder_pid);
                printf("hint: retry `codebase-memory-cli daemon status` to check responsiveness\n");
                return EXIT_FAILURE;
            }
            if (status.muted_endpoint_holder_pid != 0) {
                /* Alive process, dead runtime (2026-08-29 zombie class).
                 * "not running" here sent the operator hunting through
                 * processes, pipes, and logs by hand; name the holder and the
                 * recovery instead. */
                printf("daemon: not responding (endpoint held by pid %llu)\n",
                       (unsigned long long)status.muted_endpoint_holder_pid);
                printf("hint: that process holds the daemon endpoint but answered nothing; "
                       "its runtime is likely dead. Terminate pid %llu, then run "
                       "`codebase-memory-cli daemon start`.\n",
                       (unsigned long long)status.muted_endpoint_holder_pid);
                return EXIT_FAILURE;
            }
            printf("daemon: not running\n");
            printf("hint: `codebase-memory-cli daemon start` keeps a daemon warm so CLI "
                   "commands and hooks skip the per-command startup cost.\n");
            return EXIT_FAILURE;
        }
        if (json_output) {
            main_daemon_ctl_print_status_json(true, &status);
            return EXIT_SUCCESS;
        }
        printf("daemon: active (%s)\n", status.permanent ? "permanent" : "session-managed");
        printf("  pid: %lu\n", (unsigned long)status.daemon_pid);
        printf("  build: %s (%.12s...)\n", status.semantic_version, status.build_fingerprint);
        if (status.stopping) {
            printf("  state: stopping\n");
        }
        main_daemon_ctl_print_clients(status.client_pids, status.client_count,
                                      status.committed_clients);
        main_daemon_ctl_print_ui_configuration();
        return EXIT_SUCCESS;
    }

    if (strcmp(subcommand, "stop") == 0) {
        if (!active) {
            printf("daemon: not running (nothing to stop)\n");
            return EXIT_SUCCESS;
        }
        cbm_daemon_runtime_stop_result_t stop_result;
        if (!cbm_daemon_runtime_request_stop(endpoint, identity, MAIN_DAEMON_CTL_STOP_TIMEOUT_MS,
                                             &stop_result)) {
            (void)fprintf(stderr,
                          "error: the active daemon did not answer the stop request; "
                          "if it is stuck, terminate pid %lu directly\n",
                          (unsigned long)status.daemon_pid);
            return EXIT_FAILURE;
        }
        if (stop_result.busy) {
            printf("daemon: NOT stopped — %u committed client(s) still use it.\n",
                   (unsigned)stop_result.committed_clients);
            main_daemon_ctl_print_clients(stop_result.client_pids, stop_result.client_count,
                                          stop_result.committed_clients);
            printf("Close these sessions/commands first, then retry `daemon stop`.\n");
            return EXIT_FAILURE;
        }
        if (!stop_result.accepted) {
            printf("daemon: already stopping\n");
            return EXIT_SUCCESS;
        }
        printf("daemon: stopping (pid %lu)\n", (unsigned long)status.daemon_pid);
        return EXIT_SUCCESS;
    }

    /* start */
    if (active) {
        if (status.permanent) {
            printf("daemon: already active (permanent, pid %lu)\n",
                   (unsigned long)status.daemon_pid);
        } else {
            printf("daemon: already active (session-managed, pid %lu) — it stops with its "
                   "last session; run `daemon stop` first if you want a permanent one\n",
                   (unsigned long)status.daemon_pid);
        }
        if (!(CBM_EMBEDDED_FILE_COUNT > 0)) {
            if (requested_port > 0 || open_browser) {
                (void)fprintf(stderr, "warning: this binary was built without UI support; "
                                      "--port/--open have no effect\n");
            }
            return EXIT_SUCCESS;
        }
        cbm_ui_config_t ui_config;
        cbm_ui_config_load(&ui_config);
        if (!ui_config.ui_enabled) {
            main_daemon_ctl_print_ui_configuration();
            if (open_browser) {
                (void)fprintf(stderr,
                              "error: UI is disabled for the active daemon; browser was not "
                              "opened\n");
            }
            return open_browser ? EXIT_FAILURE : EXIT_SUCCESS;
        }
        if (requested_port > 0 && requested_port != ui_config.ui_port) {
            (void)fprintf(stderr,
                          "warning: the active daemon remains configured on port %d; stop it "
                          "before starting on --port=%d\n",
                          ui_config.ui_port, requested_port);
        }
        cbm_daemon_runtime_client_t *ui_client = NULL;
        cbm_daemon_runtime_connect_result_t connect_result;
        if (open_browser) {
            ui_client = cbm_daemon_runtime_client_connect(endpoint, identity,
                                                          MAIN_CONNECT_TIMEOUT_MS, &connect_result);
            if (!ui_client) {
                (void)fprintf(stderr,
                              "error: the active daemon generation could not be authenticated; "
                              "browser was not opened\n");
                return EXIT_FAILURE;
            }
        }
        int ui_result = main_daemon_ctl_finish_ui_open(&ui_client, ui_config.ui_port, open_browser);
        if (ui_client) {
            (void)cbm_daemon_runtime_client_close(ui_client, MAIN_CLOSE_TIMEOUT_MS);
        }
        return ui_result;
    }

    cbm_daemon_bootstrap_config_t start_config = {
        .role = CBM_DAEMON_PROCESS_BOOTSTRAP_CLIENT,
        .endpoint = endpoint,
        .identity = identity,
        .executable_path = executable_path,
        .connect_timeout_ms = MAIN_CONNECT_TIMEOUT_MS,
        .startup_timeout_ms = MAIN_DAEMON_CTL_START_TIMEOUT_MS,
        .spawn_permanent = true,
    };
    cbm_daemon_bootstrap_result_t start_result;
    cbm_daemon_bootstrap_status_t start_status =
        main_client_bootstrap_with_upgrade(&start_config, &start_result, true);
    if (start_status != CBM_DAEMON_BOOTSTRAP_CONNECTED || !start_result.client) {
        (void)fprintf(stderr, "error: %s\n",
                      start_result.message[0] ? start_result.message
                                              : "the permanent daemon could not be started");
        if (start_status == CBM_DAEMON_BOOTSTRAP_CONFLICT) {
            (void)fprintf(stderr, "hint: a daemon of a different build is active; "
                                  "`codebase-memory-cli daemon stop` retires it.\n");
        }
        return EXIT_FAILURE;
    }

    /* The committed control connection satisfied the daemon's no-client
     * startup window; configure the UI before departing.
     *
     * Both requests wait for the daemon's reply within the startup budget. The
     * connection is up, so the reply is an event that comes unless the daemon
     * dies; the old 1 s bound (MAIN_CONNECT_TIMEOUT_MS, a probe budget) decided
     * the command whenever saving the UI configuration (journaled commits to
     * _config.db) ran long on a loaded runner. */
    int ui_port = 0;
    bool ui_configured = false;
    cbm_ui_config_t ui_config;
    cbm_ui_config_load(&ui_config);
    /* A bare start inherits the saved choice, just like automatic startup.
     * Only an explicit UI request may re-enable a deliberately disabled UI
     * (cbm_ui_config_daemon_start_ui; the ui suite pins the rule). */
    bool ui_requested =
        cbm_ui_config_daemon_start_ui(&ui_config, requested_port, open_browser, &ui_port);
    if (CBM_EMBEDDED_FILE_COUNT > 0 && ui_requested) {
        uint8_t update_mask = 0x03U; /* enabled + port */
        bool context_set =
            main_set_client_context(start_result.client, ".", NULL, NULL, MAIN_CONNECT_TIMEOUT_MS);
        ui_configured = context_set &&
                        main_daemon_ctl_apply_ui_config(start_result.client, update_mask, ui_port,
                                                        MAIN_DAEMON_CTL_START_TIMEOUT_MS);
        if (!ui_configured) {
            /* Reaching here means the daemon is up: the control connection above
             * already satisfied its startup window. Only the UI handshake - two
             * requests bounded by MAIN_CONNECT_TIMEOUT_MS - came back short.
             *
             * Whether that is fatal depends on what was asked for. `--port`/`--open`
             * make the UI the point of the command, so failing to configure it is a
             * failed command. A bare `daemon start` asks for a daemon, and it got
             * one; reporting failure there sent operators hunting for a daemon that
             * was in fact running and healthy. It also made a loaded machine look
             * like a broken one, because a second of scheduling delay after an
             * abrupt shutdown is enough to miss this handshake. */
            if (requested_port > 0 || open_browser) {
                (void)fprintf(stderr,
                              "error: the daemon did not accept the UI configuration; browser was "
                              "not opened\n");
                (void)cbm_daemon_runtime_client_close(start_result.client, MAIN_CLOSE_TIMEOUT_MS);
                return EXIT_FAILURE;
            }
            (void)fprintf(stderr,
                          "warning: the daemon started but did not accept the UI configuration; "
                          "the UI is unavailable until the next `daemon start`\n");
        }
    } else if (requested_port > 0 || open_browser) {
        (void)fprintf(stderr, "warning: this binary was built without UI support; "
                              "--port/--open have no effect\n");
    }

    cbm_daemon_runtime_status_t started;
    bool started_ok = cbm_daemon_runtime_request_status(endpoint, identity,
                                                        MAIN_DAEMON_CTL_PROBE_TIMEOUT_MS, &started);
    if (started_ok) {
        printf("daemon: started (permanent, pid %lu)\n", (unsigned long)started.daemon_pid);
    } else {
        printf("daemon: started (permanent)\n");
    }
    printf("It survives idle periods and session ends; `codebase-memory-cli daemon stop` "
           "retires it.\n");
    if (CBM_EMBEDDED_FILE_COUNT > 0 && !ui_requested) {
        main_daemon_ctl_print_ui_configuration();
    }
    /* Skipped when the handshake was refused: that path announces the port as
     * warming, which would be a promise nothing is keeping. */
    int ui_result =
        (CBM_EMBEDDED_FILE_COUNT > 0 && ui_configured)
            ? main_daemon_ctl_finish_ui_open(&start_result.client, ui_port, open_browser)
            : EXIT_SUCCESS;
    if (start_result.client) {
        (void)cbm_daemon_runtime_client_close(start_result.client, MAIN_CLOSE_TIMEOUT_MS);
    }
    return ui_result;
}

int main(int argc, char **argv) {
    /* Must remain the first statement: see allocator binding contract above. */
    cbm_alloc_init();
#ifndef _WIN32
    pid_t process_initial_ppid = getppid();
#endif
#ifdef _WIN32
    {
        int win_argc = 0;
        char **win_argv = cbm_win_utf8_argv(&win_argc);
        if (win_argv) {
            argc = win_argc;
            argv = win_argv;
        }
    }
#endif
    cbm_daemon_process_role_t role = cbm_daemon_process_role(argc, argv);
    if (role == CBM_DAEMON_PROCESS_WORKER) {
        /* Before this process writes ANYTHING. A worker's stderr is a file the
         * supervisor keeps for post-mortem, and setvbuf only binds before a
         * stream's first operation — claim it here so even the "could not
         * start" messages below reach disk. The header follows once the argv
         * grammar has been validated. */
        cbm_log_set_crash_durable(true);
    }
    if (role == CBM_DAEMON_PROCESS_INVALID) {
        (void)fprintf(stderr, "codebase-memory-cli: invalid internal process arguments\n");
        return EXIT_FAILURE;
    }
#ifndef _WIN32
    if (role == CBM_DAEMON_PROCESS_DAEMON) {
        (void)umask(077);
    }
#endif

    bool configure_stateless =
        role == CBM_DAEMON_PROCESS_STATELESS && argc > 1 && strcmp(argv[1], "config") == 0;
    if ((role != CBM_DAEMON_PROCESS_STATELESS && role != CBM_DAEMON_PROCESS_HOOK_CLIENT) ||
        configure_stateless) {
        const char *settings_cache = cbm_resolve_cache_dir();
        if (settings_cache && !cbm_runtime_settings_init(settings_cache)) {
            const char *why = cbm_daemon_ipc_validation_detail();
            (void)fprintf(stderr,
                          "codebase-memory-cli: could not load saved runtime settings%s%s\n",
                          (why && why[0]) ? ": " : "", (why && why[0]) ? why : "");
            return EXIT_FAILURE;
        }
    }
    cbm_cli_set_version(CBM_VERSION);
    cbm_profile_init();
    /* The library default stays INFO (embedders and the test runner observe
     * INFO records through the sink); the process policy is applied here, as
     * early as argv can be classified: thin frontends go quiet, detached
     * daemons retain INFO lifecycle records, and physical workers require
     * INFO because those records are their supervisor's quiet-timeout
     * heartbeat. */
    bool quiet_log_default = role != CBM_DAEMON_PROCESS_DAEMON && role != CBM_DAEMON_PROCESS_WORKER;
    cbm_log_init_for_process(quiet_log_default, role == CBM_DAEMON_PROCESS_WORKER);
    if (role == CBM_DAEMON_PROCESS_LOCAL_CLI && main_cli_flag_present(argc, argv, "--quiet")) {
        /* Apply quiet before local coordination begins, not only once tool
         * dispatch is reached, so pre-dispatch WARN chatter is suppressed. */
        cbm_cli_diagnostics_configure(true, false);
    }

    const char *hook_event = NULL;
    const char *hook_dialect = NULL;
    if (role == CBM_DAEMON_PROCESS_HOOK_CLIENT &&
        !main_hook_options(argc, argv, &hook_event, &hook_dialect)) {
        return EXIT_SUCCESS; /* hook adapters are contractually fail-open */
    }

    /* Hook augmentation is contractually fail-open and time-bounded. It is
     * daemon-backed but CONNECT-ONLY: a hook never spawns a daemon (a cold
     * spawn cannot fit the fail-open budget and livelocks against the
     * last-client-exit teardown), it reuses whichever daemon a prior CLI operation or `daemon
     * start` already brought up. Arm the deadline before any cohort or daemon IPC. */
    if (role == CBM_DAEMON_PROCESS_HOOK_CLIENT) {
#ifdef CBM_ENABLE_TEST_SEAMS
        (void)atexit(main_hook_report_image_work);
#endif
#ifndef _WIN32
        cbm_hook_augment_arm_deadline();
#endif
        /* Read stdin now and bail before any cohort or daemon work when the
         * event can never produce output (an un-forced PreToolUse Bash call
         * that is not a search). With Bash in the installed matcher nearly
         * every agent command would otherwise pay for a cohort join and a
         * daemon round trip for nothing. A no-op touches no shared state, so
         * it needs no identity. Anything else is handed back via the prefetch
         * so downstream readers see stdin exactly once. */
        if (!hook_event) {
            char *hook_input = cbm_hook_augment_read_stdin();
            if (!hook_input) {
                return EXIT_SUCCESS; /* fail open, nothing to augment */
            }
            if (cbm_hook_augment_input_is_noop_for(hook_input, NULL, hook_dialect)) {
                free(hook_input);
                return EXIT_SUCCESS;
            }
            cbm_hook_augment_prefetch_stdin(hook_input);
        }
        const char *hook_settings_cache = cbm_resolve_cache_dir();
        if (hook_settings_cache && !cbm_runtime_settings_init(hook_settings_cache)) {
            return EXIT_SUCCESS;
        }
#ifndef _WIN32
        /* The first deadline bounded input and settings loading; subsequent
         * processing uses the now-resolved saved deadline. */
        cbm_hook_augment_arm_deadline();
#endif
    }

    if (role == CBM_DAEMON_PROCESS_STATELESS) {
        int result = handle_subcommand(argc, argv, NULL, NULL);
        return result >= 0 ? result : EXIT_FAILURE;
    }

    if (role == CBM_DAEMON_PROCESS_LOCAL_CLI) {
        bool feedback_enabled = main_local_cli_feedback_enabled(argc, argv);
        FILE *feedback = feedback_enabled ? stderr : NULL;
        if (feedback) {
            (void)fputs("Preparing one-shot local CBM command...\n", feedback);
            (void)fflush(feedback);
        }
        cbm_daemon_ipc_endpoint_t *local_endpoint = main_daemon_endpoint_new();
        char local_executable[MAIN_PATH_CAP];
        cbm_daemon_build_identity_t local_identity;
        cbm_project_lock_manager_t *project_locks =
            local_endpoint ? cbm_project_lock_manager_new(local_endpoint) : NULL;
        cbm_version_cohort_manager_t *cohort_manager =
            local_endpoint ? cbm_version_cohort_manager_new(local_endpoint) : NULL;
        cbm_version_cohort_lease_t *cohort_lease = NULL;
        cbm_daemon_ipc_local_transition_t *local_transition = NULL;
        main_local_maintenance_context_t maintenance_context;
        bool maintenance_context_initialized = false;
        cbm_daemon_maintenance_monitor_t *maintenance_monitor = NULL;
        cbm_daemon_conflict_t cohort_conflict;
        cbm_version_cohort_status_t cohort_status = CBM_VERSION_COHORT_IO;
        main_build_identity_status_t local_identity_status = MAIN_BUILD_IDENTITY_OK;
        int result = CBM_NOT_FOUND;
        int exit_code = EXIT_FAILURE;
        bool cleanup_ok = true;
        const char *coordination_failure = NULL;
        if (!local_endpoint) {
            coordination_failure = "endpoint";
        } else if (!project_locks) {
            coordination_failure = "project-locks";
        } else if (!cohort_manager) {
            coordination_failure = "version-cohort";
        } else if (!main_resolve_executable(argv[0], local_executable)) {
            coordination_failure = "executable-path";
        } else if ((local_identity_status = main_build_identity(&local_identity)) !=
                   MAIN_BUILD_IDENTITY_OK) {
            coordination_failure = main_build_identity_status_name(local_identity_status);
        }
        if (coordination_failure) {
            /* Name the rule that refused, not just the stage that failed.
             *
             * "(endpoint)" alone is what four separate reporters in #1533 and
             * #1574 were left with: every mode fails, `config list` included,
             * so the product cannot even be reconfigured out of it, and
             * CBM_LOG_LEVEL=debug adds nothing. One of them had to build an
             * instrumented binary to discover that a single ACE on an ancestor
             * of %LOCALAPPDATA% was the cause. The validation detail already
             * holds that — it names the directory, the offending SID and the
             * right it granted — and the daemon-endpoint path a few hundred
             * lines below has printed it since #1582. This path did not. */
            const char *why = cbm_daemon_ipc_validation_detail();
            (void)fprintf(
                stderr,
                "codebase-memory-cli: secure CLI coordination could not be created (%s)%s%s\n",
                coordination_failure, (why && why[0]) ? ": " : "", (why && why[0]) ? why : "");
            if (strcmp(coordination_failure, "endpoint") == 0) {
                main_print_runtime_dir_hint();
            }
            goto local_cli_cleanup;
        }
        cbm_http_server_set_binary_path(local_executable);

        uint64_t admission_deadline = main_deadline_after(MAIN_STARTUP_TIMEOUT_MS);
        cohort_status = cbm_version_cohort_acquire(
            cohort_manager, &local_identity, admission_deadline, &cohort_lease, &cohort_conflict);
        bool read_only_join = !cohort_lease &&
                              (cohort_status == CBM_VERSION_COHORT_UNSAFE ||
                               cohort_status == CBM_VERSION_COHORT_IO) &&
                              main_invocation_is_local_read(argc, argv);
        if (read_only_join) {
            cohort_status = cbm_version_cohort_acquire_read_only(cohort_manager, &local_identity,
                                                                 admission_deadline, &cohort_lease,
                                                                 &cohort_conflict);
            if (cohort_status == CBM_VERSION_COHORT_OK ||
                cohort_status == CBM_VERSION_COHORT_UNVERIFIED) {
                if (cohort_status == CBM_VERSION_COHORT_UNVERIFIED) {
                    (void)fprintf(stderr, "codebase-memory-cli: warning: cohort identity record "
                                          "is empty; using a read-only lifetime lease without "
                                          "verified build identity\n");
                }
                /* Lifetime SH keeps activation from changing the binary or
                 * cache during this local read. The writable startup
                 * transition and maintenance monitor are unavailable. */
                result = handle_subcommand(argc, argv, NULL, NULL);
                exit_code = result >= 0 ? result : EXIT_FAILURE;
                goto local_cli_cleanup;
            }
        }
        if (cohort_status != CBM_VERSION_COHORT_OK) {
            main_report_cohort_failure(local_endpoint, &local_identity, cohort_status,
                                       &cohort_conflict,
                                       "CLI exact-build admission could not be verified; retry "
                                       "after active CBM operations exit",
                                       true);

            goto local_cli_cleanup;
        }
        main_local_maintenance_context_init(&maintenance_context);
        maintenance_context_initialized = true;
        maintenance_monitor =
            cbm_daemon_maintenance_monitor_start(cohort_manager, main_local_command_cancel,
                                                 &maintenance_context, EXIT_FAILURE, "CLI command");
        if (!maintenance_monitor) {
            (void)fprintf(stderr,
                          "codebase-memory-cli: CLI maintenance observer could not start safely\n");
            goto local_cli_cleanup;
        }

        int transition_status =
            main_local_transition_acquire(local_endpoint, feedback, &local_transition);
        if (transition_status != 1 || !local_transition) {
            if (transition_status == 0) {
                /* The backstop fired. Name both explanations: after this much
                 * waiting the likely causes are a peer that is genuinely stuck,
                 * or (on Windows) a lock left behind by a force-killed process
                 * that the OS has not reclaimed. "Busy" alone sent reporters
                 * hunting for a CBM session that had already exited. */
                (void)fprintf(stderr,
                              "codebase-memory-cli: CLI startup coordination stayed busy for "
                              "%d seconds. Either another CBM command is still running, or a "
                              "previous one was force-killed and the operating system has not "
                              "released its lock yet. Check for running CBM processes; if there "
                              "are none, retry shortly.\n",
                              MAIN_STARTUP_CONTENTION_CEILING_MS / 1000);
            } else {
                (void)fprintf(stderr, "codebase-memory-cli: CLI startup coordination could not "
                                      "be verified safely; retry after active CBM sessions "
                                      "exit\n");
            }
            goto local_cli_cleanup;
        }
        int seal_status = cbm_daemon_ipc_local_transition_seal_legacy(local_transition);
        if (seal_status != 1) {
            if (seal_status == 0) {
                (void)cbm_version_cohort_log_uncoordinated_daemon(&local_identity);
            }
            (void)fprintf(stderr, "codebase-memory-cli: CBM CLI could not start because a "
                                  "pre-coordination or unverified CBM generation is active; close "
                                  "all CBM sessions and commands, then retry\n");
            goto local_cli_cleanup;
        }

        cbm_version_cohort_daemon_presence_t daemon_presence =
            cbm_version_cohort_daemon_presence_under_transition(cohort_manager, local_endpoint,
                                                                local_transition);
        if (daemon_presence != CBM_VERSION_COHORT_DAEMON_ABSENT &&
            daemon_presence != CBM_VERSION_COHORT_DAEMON_COORDINATED) {
            if (daemon_presence == CBM_VERSION_COHORT_DAEMON_UNCOORDINATED) {
                (void)cbm_version_cohort_log_uncoordinated_daemon(&local_identity);
                (void)fprintf(stderr, "codebase-memory-cli: CBM CLI could not start because "
                                      "an active pre-coordination or unverified CBM daemon is "
                                      "running. Close all CBM sessions and commands, then "
                                      "retry.\n");
            } else {
                (void)fprintf(stderr, "codebase-memory-cli: active daemon coordination could "
                                      "not be verified safely; retry after active CBM sessions "
                                      "exit\n");
            }
            goto local_cli_cleanup;
        }
        if (!cbm_daemon_ipc_local_transition_begin_work(local_transition)) {
            (void)fprintf(stderr, "codebase-memory-cli: CLI startup coordination could not enter "
                                  "local work safely\n");
            goto local_cli_cleanup;
        }

        result = handle_subcommand(argc, argv, project_locks, &maintenance_context);
        exit_code = result >= 0 ? result : EXIT_FAILURE;

    local_cli_cleanup:
        main_local_maintenance_finish(&maintenance_monitor, &maintenance_context,
                                      maintenance_context_initialized, "CLI command");
        cleanup_ok = main_project_lock_manager_close(&project_locks) && cleanup_ok;
        cleanup_ok = main_local_transition_close(&local_transition) && cleanup_ok;
        /* Lifetime is the final coordination token released. The mutation
         * barrier must not prove every old participant gone while this process
         * still owns a local transition or project mutation lease. */
        cleanup_ok = main_version_cohort_close(&cohort_lease, &cohort_manager) && cleanup_ok;
        cbm_daemon_ipc_endpoint_free(local_endpoint);
        if (!cleanup_ok) {
            main_report_client_failure("CLI coordination cleanup failed");
            return EXIT_FAILURE;
        }
        return exit_code;
    }

    char executable_path[MAIN_PATH_CAP];
    cbm_daemon_build_identity_t identity;
    if (!main_resolve_executable(argv[0], executable_path)) {
        (void)fprintf(stderr,
                      "codebase-memory-cli: exact executable identity could not be verified "
                      "(executable-path)\n");
        return role == CBM_DAEMON_PROCESS_HOOK_CLIENT ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    main_build_identity_status_t identity_status =
        main_build_identity_ex(&identity, role != CBM_DAEMON_PROCESS_HOOK_CLIENT);
    if (identity_status != MAIN_BUILD_IDENTITY_OK) {
        const char *validation_detail = cbm_daemon_ipc_validation_detail();
        (void)fprintf(stderr,
                      "codebase-memory-cli: exact executable identity could not be verified "
                      "(%s)%s%s\n",
                      main_build_identity_status_name(identity_status),
                      validation_detail[0] ? " - " : "", validation_detail);
        if (identity_status == MAIN_BUILD_IDENTITY_CACHE_PRIVATE) {
            (void)fprintf(stderr, "codebase-memory-cli: this is the cache directory check. Set "
                                  "CBM_CACHE_DIR to an owner-private directory to change the cache "
                                  "location. The coordination directory is checked separately and "
                                  "needs CBM_RUNTIME_DIR; see docs/CONFIGURATION.md.\n");
        }
        return role == CBM_DAEMON_PROCESS_HOOK_CLIENT ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    cbm_http_server_set_binary_path(executable_path);

    if (role == CBM_DAEMON_PROCESS_WORKER) {
        cbm_index_worker_invocation_t invocation;
        cbm_index_worker_argv_status_t worker_status =
            cbm_index_worker_parse_process_argv(argc, argv, &invocation);
        if (worker_status != CBM_INDEX_WORKER_ARGV_VALID) {
            (void)fprintf(stderr, "CBM index worker could not start: %s\n",
                          cbm_index_worker_argv_status_message(worker_status));
            return EXIT_FAILURE;
        }
        /* First thing a worker records, and the only thing six 0-byte-log
         * reports were missing: who I am, what I was asked to index, with what
         * arguments. Everything below here can crash and the log still names
         * the run. */
        char *worker_repo_path = cbm_json_arg_string(invocation.args_json, "repo_path");
        cbm_index_worker_log_begin(invocation.args_json, worker_repo_path);
        free(worker_repo_path);
        cbm_daemon_ipc_endpoint_t *worker_endpoint = cbm_daemon_bootstrap_endpoint_new(NULL);
        cbm_project_lock_manager_t *worker_project_locks =
            worker_endpoint ? cbm_project_lock_manager_new(worker_endpoint) : NULL;
        cbm_version_cohort_manager_t *worker_cohort_manager =
            worker_endpoint ? cbm_version_cohort_manager_new(worker_endpoint) : NULL;
        cbm_version_cohort_lease_t *worker_cohort_lease = NULL;
        cbm_daemon_ipc_local_transition_t *worker_transition = NULL;
        main_local_maintenance_context_t worker_maintenance_context;
        bool worker_maintenance_context_initialized = false;
        cbm_daemon_maintenance_monitor_t *worker_maintenance_monitor = NULL;
        cbm_daemon_conflict_t worker_conflict;
        int result = CBM_NOT_FOUND;
        bool worker_cleanup_ok = true;
        cbm_version_cohort_status_t worker_cohort_status =
            worker_project_locks && worker_cohort_manager
                ? cbm_version_cohort_acquire(worker_cohort_manager, &identity,
                                             main_deadline_after(MAIN_STARTUP_TIMEOUT_MS),
                                             &worker_cohort_lease, &worker_conflict)
                : CBM_VERSION_COHORT_IO;
        if (worker_cohort_status != CBM_VERSION_COHORT_OK) {
            char message[CBM_DAEMON_CONFLICT_MESSAGE_SIZE];
            bool formatted = worker_cohort_status == CBM_VERSION_COHORT_CONFLICT &&
                             cbm_daemon_conflict_format(&worker_conflict, message, sizeof(message));
            if (worker_cohort_status == CBM_VERSION_COHORT_CONFLICT) {
                (void)cbm_version_cohort_log_conflict(&worker_conflict);
            }
            (void)fprintf(stderr, "CBM index worker could not start: %s\n",
                          formatted ? message : "exact-build admission failed");
            goto worker_cleanup;
        }

        main_local_maintenance_context_init(&worker_maintenance_context);
        worker_maintenance_context_initialized = true;
        worker_maintenance_monitor = cbm_daemon_maintenance_monitor_start(
            worker_cohort_manager, main_local_command_cancel, &worker_maintenance_context,
            EXIT_FAILURE, "index worker");
        if (!worker_maintenance_monitor) {
            (void)fprintf(stderr,
                          "CBM index worker could not start: maintenance observer unavailable\n");
            goto worker_cleanup;
        }

        int worker_transition_status =
            main_local_transition_acquire(worker_endpoint, NULL, &worker_transition);
        if (worker_transition_status != 1 || !worker_transition) {
            (void)fprintf(stderr, "CBM index worker could not start: local coordination %s\n",
                          worker_transition_status == 0 ? "remained busy"
                                                        : "could not be verified safely");
            goto worker_cleanup;
        }
        int worker_seal_status = cbm_daemon_ipc_local_transition_seal_legacy(worker_transition);
        if (worker_seal_status != 1) {
            if (worker_seal_status == 0) {
                (void)cbm_version_cohort_log_uncoordinated_daemon(&identity);
            }
            (void)fprintf(stderr, "CBM index worker could not start: a pre-coordination or "
                                  "unverified CBM generation is active\n");
            goto worker_cleanup;
        }
        cbm_version_cohort_daemon_presence_t worker_daemon_presence =
            cbm_version_cohort_daemon_presence_under_transition(worker_cohort_manager,
                                                                worker_endpoint, worker_transition);
        if (worker_daemon_presence != CBM_VERSION_COHORT_DAEMON_ABSENT &&
            worker_daemon_presence != CBM_VERSION_COHORT_DAEMON_COORDINATED) {
            if (worker_daemon_presence == CBM_VERSION_COHORT_DAEMON_UNCOORDINATED) {
                (void)cbm_version_cohort_log_uncoordinated_daemon(&identity);
            }
            (void)fprintf(stderr, "CBM index worker could not start: active daemon coordination "
                                  "could not be verified safely\n");
            goto worker_cleanup;
        }
        if (!cbm_daemon_ipc_local_transition_begin_work(worker_transition)) {
            (void)fprintf(stderr, "CBM index worker could not start: local coordination could not "
                                  "enter worker execution\n");
            goto worker_cleanup;
        }
        cbm_index_set_worker_role_options(true, invocation.response_out, invocation.single_thread,
                                          invocation.marker_file, invocation.quarantine_file,
                                          invocation.memory_budget_bytes, invocation.stage_token);
        cbm_index_set_worker_publish_fence(invocation.publish_fence_file);
#ifndef _WIN32
        /* Split into three ordered steps rather than one condition, because the
         * ORDER is load-bearing and the middle step only exists in test builds:
         *   1. establish the isolated process group,
         *   2. (test builds) start the crash-orphan probe, which must inherit
         *      that group and must fork BEFORE the watchdog thread exists —
         *      forking a multithreaded process is the bug this ordering avoids,
         *   3. start the parent-death watchdog thread.
         * Keeping the probe inside a single `||` chain made its call
         * unconditional in the source, so with the seam compiled out cppcheck
         * correctly reported `!probe()` as always false. Guarding the STEP, not
         * stubbing the function, means release builds simply do not have it. */
        if (!worker_prepare_process_group()) {
            worker_containment_unavailable("own process group not established");
        }
        if (process_initial_ppid <= 1) {
            worker_containment_unavailable("no supervising parent at startup");
        }
        if (getppid() != process_initial_ppid) {
            worker_containment_unavailable("parent changed since startup");
        }
#ifdef CBM_ENABLE_TEST_SEAMS
        if (!worker_start_watchdog_test_descendant()) {
            worker_containment_unavailable("watchdog test descendant refused");
        }
#endif
        if (!worker_start_parent_watchdog(process_initial_ppid)) {
            worker_containment_unavailable("parent-death watchdog would not start");
        }
#endif
        cbm_index_supervisor_mark_host();
        result = handle_subcommand(argc, argv, worker_project_locks, &worker_maintenance_context);

    worker_cleanup:
        main_local_maintenance_finish(&worker_maintenance_monitor, &worker_maintenance_context,
                                      worker_maintenance_context_initialized, "index worker");
        worker_cleanup_ok =
            main_project_lock_manager_close(&worker_project_locks) && worker_cleanup_ok;
        worker_cleanup_ok = main_local_transition_close(&worker_transition) && worker_cleanup_ok;
        /* As in the parent CLI, release cohort lifetime last so activation
         * cannot overtake physical-worker coordination cleanup. */
        worker_cleanup_ok =
            main_version_cohort_close(&worker_cohort_lease, &worker_cohort_manager) &&
            worker_cleanup_ok;
        cbm_daemon_ipc_endpoint_free(worker_endpoint);
        if (!worker_cleanup_ok || worker_cohort_status != CBM_VERSION_COHORT_OK || result < 0) {
            return EXIT_FAILURE;
        }
        return result;
    }

    cbm_daemon_ipc_endpoint_t *endpoint = main_daemon_endpoint_new();
    if (!endpoint) {
        /* Include the validation detail so endpoint ownership/ancestry refusals
         * name the directory and rule that failed. */
        const char *why = cbm_daemon_ipc_validation_detail();
        char message[CBM_DAEMON_CONFLICT_MESSAGE_SIZE];
        (void)snprintf(message, sizeof(message), "secure daemon endpoint could not be created%s%s",
                       (why && why[0]) ? ": " : "", (why && why[0]) ? why : "");
        main_report_client_failure(message);
        main_print_runtime_dir_hint();
        return EXIT_FAILURE;
    }

    if (role == CBM_DAEMON_PROCESS_DAEMON_CTL) {
        int ctl_result = main_run_daemon_ctl(argc, argv, endpoint, &identity, executable_path);
        cbm_daemon_ipc_endpoint_free(endpoint);
        return ctl_result;
    }

    if (role == CBM_DAEMON_PROCESS_DAEMON) {
        setup_signal_handlers();
#ifdef CBM_ENABLE_TEST_SEAMS
        main_daemon_apply_unproven_seam();
#endif
        cbm_daemon_host_config_t host_config = {
            .endpoint = endpoint,
            .identity = identity,
            .executable_path = executable_path,
            .stop_requested = &g_shutdown,
            /* The role classifier already enforced the byte-exact grammar:
             * argc==3 can only be the permanent spawn shape. */
            .permanent = argc == 3,
        };
        int result = cbm_daemon_host_run(&host_config);
        cbm_daemon_ipc_endpoint_free(endpoint);
        return result == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }

#ifdef CBM_ENABLE_TEST_SEAMS
    /* #1388 test seam: let one binary present a foreign build fingerprint as a
     * hook client, so the daemon-conflict reporting path is testable without
     * building a second binary. */
    static char seam_hook_build[CBM_DAEMON_BUILD_FINGERPRINT_SIZE];
    const char *seam_forced_build = cbm_safe_getenv("CBM_TEST_HOOK_CLIENT_BUILD", seam_hook_build,
                                                    sizeof(seam_hook_build), NULL);
    if (role == CBM_DAEMON_PROCESS_HOOK_CLIENT && seam_forced_build && seam_forced_build[0]) {
        identity.build_fingerprint = seam_hook_build;
    }
#endif

    /* #2683: a hook without a self-computed build joins the active cohort,
     * adopts its build as an unproven claim, and leaves the proof to the
     * daemon (HELLO_UNPROVEN). It never claims a cohort by itself. */
    static char hook_adopted_build[CBM_DAEMON_BUILD_FINGERPRINT_SIZE];
    bool hook_build_unproven =
        role == CBM_DAEMON_PROCESS_HOOK_CLIENT && identity.build_fingerprint == NULL;
    cbm_version_cohort_manager_t *client_cohort_manager = cbm_version_cohort_manager_new(endpoint);
    cbm_version_cohort_lease_t *client_cohort_lease = NULL;
    cbm_daemon_conflict_t client_cohort_conflict;
    uint64_t client_cohort_deadline =
        main_deadline_after(role == CBM_DAEMON_PROCESS_HOOK_CLIENT ? MAIN_HOOK_REQUEST_TIMEOUT_MS
                                                                   : main_startup_timeout_ms());
    cbm_version_cohort_status_t client_cohort_status = CBM_VERSION_COHORT_IO;
    if (client_cohort_manager && hook_build_unproven) {
        client_cohort_status = cbm_version_cohort_join_active(
            client_cohort_manager, &identity, client_cohort_deadline, &client_cohort_lease,
            &client_cohort_conflict, hook_adopted_build);
        if (client_cohort_status == CBM_VERSION_COHORT_OK) {
            identity.build_fingerprint = hook_adopted_build;
        }
    } else if (client_cohort_manager) {
        client_cohort_status =
            cbm_version_cohort_acquire(client_cohort_manager, &identity, client_cohort_deadline,
                                       &client_cohort_lease, &client_cohort_conflict);
    }
    if (client_cohort_status == CBM_VERSION_COHORT_ABSENT) {
        /* Nothing holds the cohort, so no daemon is serving: same as a
         * connect that finds no daemon. */
        main_hook_report_absent_daemon(hook_dialect);
        (void)main_version_cohort_close(&client_cohort_lease, &client_cohort_manager);
        cbm_daemon_ipc_endpoint_free(endpoint);
        return EXIT_SUCCESS;
    }
    if (client_cohort_status != CBM_VERSION_COHORT_OK) {
        main_report_cohort_failure(endpoint, &identity, client_cohort_status,
                                   &client_cohort_conflict, "client exact-build admission failed",
                                   role != CBM_DAEMON_PROCESS_HOOK_CLIENT);

        if (role == CBM_DAEMON_PROCESS_HOOK_CLIENT &&
            client_cohort_status == CBM_VERSION_COHORT_CONFLICT) {
            main_hook_report_conflicted_daemon(hook_dialect);
        }
        (void)main_version_cohort_close(&client_cohort_lease, &client_cohort_manager);
        cbm_daemon_ipc_endpoint_free(endpoint);
        return role == CBM_DAEMON_PROCESS_HOOK_CLIENT ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    if (role == CBM_DAEMON_PROCESS_HOOK_CLIENT) {
        /* Connect-only: recycle an active daemon or fail open fast. */
        cbm_daemon_runtime_connect_result_t hook_connect;
        cbm_daemon_runtime_client_t *hook_client =
            hook_build_unproven
                ? cbm_daemon_runtime_client_connect_unproven(
                      endpoint, &identity, MAIN_HOOK_CONNECT_TIMEOUT_MS, &hook_connect)
                : cbm_daemon_runtime_client_connect(endpoint, &identity,
                                                    MAIN_HOOK_CONNECT_TIMEOUT_MS, &hook_connect);
        if (!hook_client && hook_build_unproven &&
            hook_connect.status == CBM_DAEMON_RUNTIME_CONNECT_PROOF_REQUIRED &&
            cbm_index_supervisor_capture_build_fingerprint()) {
            /* The daemon could not examine this image (sandbox, ptrace
             * policy, ephemeral path): prove the build the old way. A
             * different build then meets the normal conflict below. */
            identity.build_fingerprint = cbm_index_supervisor_build_fingerprint();
            hook_client = cbm_daemon_runtime_client_connect(
                endpoint, &identity, MAIN_HOOK_CONNECT_TIMEOUT_MS, &hook_connect);
        }
        cbm_daemon_ipc_endpoint_free(endpoint);
#ifdef CBM_ENABLE_TEST_SEAMS
        main_hook_admitted_seam = hook_client != NULL;
#endif
        if (!hook_client) {
            if (hook_connect.status == CBM_DAEMON_RUNTIME_CONNECT_CONFLICT) {
                char conflict_detail[CBM_DAEMON_CONFLICT_MESSAGE_SIZE];
                if (cbm_daemon_conflict_format(&hook_connect.conflict, conflict_detail,
                                               sizeof(conflict_detail))) {
                    (void)fprintf(stderr, "codebase-memory-cli: %s\n", conflict_detail);
                }
                main_hook_report_conflicted_daemon(hook_dialect);
            } else if (hook_connect.status == CBM_DAEMON_RUNTIME_CONNECT_REJECTED ||
                       hook_connect.status == CBM_DAEMON_RUNTIME_CONNECT_PROOF_REQUIRED ||
                       hook_connect.muted_endpoint_holder_pid != 0) {
                main_hook_report_unadmitted_daemon(hook_dialect, &hook_connect);
            } else {
                main_hook_report_absent_daemon(hook_dialect);
            }
            (void)main_version_cohort_close(&client_cohort_lease, &client_cohort_manager);
            return EXIT_SUCCESS;
        }
#ifdef _WIN32
        /* Windows keeps the upstream fixed augmentation budget, armed only
         * after the authenticated connection. */
        cbm_hook_augment_arm_deadline();
#endif
        /* Fail-open: a hook must never block the caller's tool use, so the
         * exit code is EXIT_SUCCESS even when augmentation failed — the
         * frontend already emitted any visible notice. */
        (void)main_run_hook_frontend(hook_client, hook_event, hook_dialect);
        (void)cbm_daemon_runtime_client_close(hook_client, MAIN_HOOK_CLOSE_TIMEOUT_MS);
        (void)main_version_cohort_close(&client_cohort_lease, &client_cohort_manager);
        return EXIT_SUCCESS;
    }

    cbm_daemon_bootstrap_config_t bootstrap_config = {
        .role = role,
        .endpoint = endpoint,
        .identity = &identity,
        .executable_path = executable_path,
        .connect_timeout_ms = MAIN_CONNECT_TIMEOUT_MS,
        .startup_timeout_ms = main_startup_timeout_ms(),
    };
    cbm_daemon_bootstrap_result_t bootstrap_result;
    cbm_daemon_bootstrap_status_t bootstrap_status =
        main_client_bootstrap_with_upgrade(&bootstrap_config, &bootstrap_result, true);
    if (bootstrap_status != CBM_DAEMON_BOOTSTRAP_CONNECTED || !bootstrap_result.client) {
        main_report_client_bootstrap_failure(&bootstrap_result);
        (void)main_version_cohort_close(&client_cohort_lease, &client_cohort_manager);
        return EXIT_FAILURE;
    }

    g_daemon_client = bootstrap_result.client;

    /* No public invocation is classified as a bootstrap-only client. Reaching
     * this tail therefore indicates internal role-classification drift. */
    (void)fprintf(stderr, "codebase-memory-cli: internal client role has no CLI frontend\n");
    (void)cbm_daemon_runtime_client_close(g_daemon_client, MAIN_CLOSE_TIMEOUT_MS);
    g_daemon_client = NULL;
    (void)main_version_cohort_close(&client_cohort_lease, &client_cohort_manager);
    return EXIT_FAILURE;
}
