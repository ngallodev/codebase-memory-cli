/* Store-only suite runner for local iteration with the normal test objects. */
#include "test_framework.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#define STORE_SUITES(X)   \
    X(store_nodes)        \
    X(store_edges)        \
    X(store_impact)       \
    X(store_scope)        \
    X(store_graph_digest) \
    X(store_search)       \
    X(store_bulk)         \
    X(store_pragmas)      \
    X(store_checkpoint)   \
    X(dump_verify_io)     \
    X(store_arch)         \
    X(architecture_projection)

#define DECLARE_SUITE(name) extern void suite_##name(void);
STORE_SUITES(DECLARE_SUITE)
#undef DECLARE_SUITE

static const struct {
    const char *name;
    void (*run)(void);
} suites[] = {
#define SUITE_ENTRY(name) {#name, suite_##name},
    STORE_SUITES(SUITE_ENTRY)
#undef SUITE_ENTRY
};

int tf_pass_count, tf_fail_count, tf_skip_count, tf_deselected_count;
const char *tf_current_suite;

bool tf_test_selected(const char *test) {
    (void)test;
    return true;
}

bool tf_test_list_mode(void) {
    return false;
}

void tf_list_test(const char *test) {
    (void)test;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--build-config") == 0) {
#ifdef _WIN32
        if (_setmode(_fileno(stdout), _O_BINARY) == -1) {
            return 2;
        }
#endif
#if defined(CBM_SANITIZED_BUILD) && CBM_SANITIZED_BUILD
        const int sanitized = 1;
#else
        const int sanitized = 0;
#endif
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
        const int test_seams = 1;
#else
        const int test_seams = 0;
#endif
        printf("sanitized=%d test_seams=%d\n", sanitized, test_seams);
        return 0;
    }

    const size_t count = sizeof(suites) / sizeof(suites[0]);
    bool selected[sizeof(suites) / sizeof(suites[0])] = {false};
    if (argc < 2) {
        fputs("Specify at least one store suite.\n", stderr);
        return 2;
    }
    for (int arg = 1; arg < argc; arg++) {
        size_t i = 0;
        while (i < count && strcmp(argv[arg], suites[i].name) != 0) {
            i++;
        }
        if (i == count) {
            fprintf(stderr, "Unknown store suite: %s\n", argv[arg]);
            return 2;
        }
        selected[i] = true;
    }
    for (size_t i = 0; i < count; i++) {
        if (selected[i]) {
            tf_current_suite = suites[i].name;
            printf("\n=== %s ===\n", tf_current_suite);
            suites[i].run();
        }
    }
    TEST_SUMMARY();
}
