#ifndef POCAT_TEST_MAIN_H
#define POCAT_TEST_MAIN_H
/* Shared command-line handling for suites (Unity built with UNITY_USE_COMMAND_LINE_ARGS).
 *   <suite> -l          list test names and exit
 *   <suite> -f <text>   run only tests whose name contains <text>
 *   <suite> -n <name>   run only the test with exactly this name
 *   <suite> -x <text>   exclude tests whose name contains <text>
 * Usage in a suite:
 *   int main(int argc, char **argv) {
 *       if (pocat_parse_args(argc, argv) != 0) return 1;
 *       POCAT_BEGIN(); POCAT_RUN_TEST(test_x); ... return POCAT_END();
 *   }
 */
#include "unity.h"
#include <stdio.h>
#include <string.h>

static int pocat_list_only = 0;

static inline int pocat_parse_args(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-l") == 0) { pocat_list_only = 1; return 0; }
    }
    return UnityParseOptions(argc, argv);   /* -f <substr>, -n <exact>, -x <exclude> */
}

#define POCAT_BEGIN() do { if (!pocat_list_only) { UNITY_BEGIN(); } } while (0)
#define POCAT_END()   (pocat_list_only ? 0 : UNITY_END())

#define POCAT_RUN_TEST(fn) do { \
        if (pocat_list_only) { printf("%s\n", #fn); break; } \
        Unity.CurrentTestName = #fn; \
        if (UnityTestMatches()) { RUN_TEST(fn); } \
    } while (0)

/**
 * @brief First line of every test that reproduces a known production bug (rule R4 in test/README.md).
 * @param msg "KNOWN BUG <ID>: <one line>", the same text the test is ignored with.
 * @details
 * - Default build: the test is ignored with @p msg (TEST_IGNORE_MESSAGE), so
 *   the run stays green while the bug is still open and stays visible as IGNORE.
 * - Built with -DPOCAT_RUN_KNOWN_BUGS=ON (`bash run_tests.sh --known-bugs ...`):
 *   the test prints @p msg and runs its real assertions, so it FAILS while the
 *   bug is there. This demonstrates the bug; once it is fixed, the test passes
 *   in this mode and the POCAT_KNOWN_BUG line can be deleted.
 */
#ifdef POCAT_RUN_KNOWN_BUGS
#define POCAT_KNOWN_BUG(msg) \
    printf("%s:%d:%s:RUNNING %s\n", __FILE__, __LINE__, Unity.CurrentTestName, (msg))
#else
#define POCAT_KNOWN_BUG(msg) TEST_IGNORE_MESSAGE(msg)
#endif

#endif
