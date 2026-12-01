// Minimal unit test support for the host-side tests
#ifndef BLUESCSI_TEST_H
#define BLUESCSI_TEST_H

#include <stdio.h>
#include <stdint.h>
#include <vector>

struct TestCase
{
    const char *name;
    void (*fn)();
};

std::vector<TestCase> &testRegistry();
extern int g_test_failures;

struct TestRegistrar
{
    TestRegistrar(const char *name, void (*fn)()) { testRegistry().push_back({name, fn}); }
};

#define TEST(name) \
    static void name(); \
    static TestRegistrar name##_registrar(#name, name); \
    static void name()

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            printf("  %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
            g_test_failures++; \
        } \
    } while (0)

#define CHECK_EQ(actual, expected) \
    do { \
        long long a_ = (long long)(actual); \
        long long e_ = (long long)(expected); \
        if (a_ != e_) { \
            printf("  %s:%d: %s == %lld, expected %s == %lld\n", __FILE__, __LINE__, #actual, a_, #expected, e_); \
            g_test_failures++; \
        } \
    } while (0)

#endif
