// Runs every registered test and reports the failed checks
#include "test.h"
#include <string.h>

int g_test_failures = 0;

std::vector<TestCase> &testRegistry()
{
    static std::vector<TestCase> registry;
    return registry;
}

int main(int argc, char **argv)
{
    int failed_tests = 0;
    int run = 0;
    for (const TestCase &t : testRegistry())
    {
        if (argc > 1 && strstr(t.name, argv[1]) == NULL) continue;
        int before = g_test_failures;
        t.fn();
        run++;
        if (g_test_failures != before)
        {
            printf("FAIL %s\n", t.name);
            failed_tests++;
        }
    }
    printf("%d tests, %d failed\n", run, failed_tests);
    return failed_tests ? 1 : 0;
}
