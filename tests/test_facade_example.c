/* ADR-0019 F2: runs the reference quickstart example as a ctest (AC7).
 *
 * tests/examples/facade_quickstart.c IS the open -> query -> iterate -> close
 * example in docs/api/consumer-facade.md. This runner execs that built program
 * (under ASan+UBSan via the same sanitized build) and asserts it exits 0, so the
 * documented example can never silently rot. No shell is spawned (fork+execl). */
#define _POSIX_C_SOURCE 200809L

#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "unity.h"

#ifndef CDB_QUICKSTART_BIN
#define CDB_QUICKSTART_BIN "./facade_quickstart"
#endif
#ifndef CDB_TEST_TMPDIR
#define CDB_TEST_TMPDIR "."
#endif

void setUp(void)
{
}
void tearDown(void)
{
}

/* AC7: the documented example compiles and exits 0 at runtime. */
static void test_quickstart_example_runs(void)
{
    pid_t pid = fork();
    TEST_ASSERT_TRUE_MESSAGE(pid >= 0, "fork failed");

    if (pid == 0) {
        /* Child: exec the example with the test's temp dir as its working root.
         * Trusted, build-time-fixed binary path - no shell, no user input. */
        execl(CDB_QUICKSTART_BIN, CDB_QUICKSTART_BIN, CDB_TEST_TMPDIR, (char *)NULL);
        _exit(127); /* exec failed */
    }

    int status = 0;
    TEST_ASSERT_EQUAL_INT(pid, waitpid(pid, &status, 0));
    TEST_ASSERT_TRUE_MESSAGE(WIFEXITED(status), "quickstart did not exit normally");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, WEXITSTATUS(status), "quickstart example exited non-zero");
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_quickstart_example_runs);
    return UNITY_END();
}
