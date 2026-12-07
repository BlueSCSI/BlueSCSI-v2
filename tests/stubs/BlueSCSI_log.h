// Logging for the host-side tests: messages print when TEST_LOG is set in
// the environment.
#ifndef BLUESCSI_LOG_H
#define BLUESCSI_LOG_H

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

inline bool testLogEnabled()
{
    static int enabled = getenv("TEST_LOG") != NULL;
    return enabled;
}

inline void testLogPart(const char *s) { printf("%s", s); }
inline void testLogPart(int v) { printf("%d", v); }
inline void testLogPart(unsigned v) { printf("%u", v); }
inline void testLogPart(long v) { printf("%ld", v); }
inline void testLogPart(unsigned long v) { printf("%lu", v); }
inline void testLogPart(long long v) { printf("%lld", v); }
inline void testLogPart(unsigned long long v) { printf("%llu", v); }

template<typename... Params>
inline void logmsg(Params... params)
{
    if (!testLogEnabled()) return;
    (testLogPart(params), ...);
    printf("\n");
}

template<typename... Params>
inline void dbgmsg(Params... params)
{
    logmsg(params...);
}

#endif
