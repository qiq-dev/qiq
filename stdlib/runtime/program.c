// The running program: command-line arguments, exiting with a status, and
// environment variables.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "qiq_runtime.h"

static int qiq_argument_count = 0;
static char **qiq_arguments = NULL;

// Called first thing by every program's main.
void qiq_set_arguments(int32_t argc, char **argv) {
    qiq_argument_count = argc;
    qiq_arguments = argv;
}

// Whether the text is valid UTF-8, as every qiq string must be.
static bool qiq_valid_utf8(const unsigned char *text) {
    while (*text != '\0') {
        unsigned char first = *text;
        size_t width = first < 0x80 ? 1
            : (first & 0xe0) == 0xc0 ? 2
            : (first & 0xf0) == 0xe0 ? 3
            : (first & 0xf8) == 0xf0 ? 4
            : 0;
        if (width == 0) return false;
        for (size_t offset = 1; offset < width; offset++) {
            if ((text[offset] & 0xc0) != 0x80) return false;
        }
        text += width;
    }
    return true;
}

// argv(): the program (element 0) and its arguments, as a new array.
QIQ_GUARDED(void *, qiq_stdlib_argv, NULL, (void), ()) {
    void *array = qiq_array_create(qiq_argument_count, sizeof(char *), QIQ_ELEMENTS_ARE_REFERENCES);
    char **data = QIQ_ARRAY_DATA(array);
    for (int index = 0; index < qiq_argument_count; index++) {
        const char *argument = qiq_arguments[index];
        if (!qiq_valid_utf8((const unsigned char *)argument)) {
            qiq_release(array);
            qiq_throwf(QIQ_INVALID_UTF8_EXCEPTION, "command-line argument %d is not valid UTF-8", index);
        }
        data[index] = qiq_string_from(argument, strlen(argument));
    }
    return array;
}

// exit(status): flushes output and ends the program. finally blocks don't run.
QIQ_GUARDED_VOID(qiq_stdlib_exit, (int64_t status), (status)) {
    if (status < 0 || status > 255) {
        qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "exit status must be 0 to 255, found %lld", (long long)status);
    }
    fflush(stdout);
    exit((int)status);
}

// Checks a name for setenv and unsetenv.
static void qiq_check_variable_name(const char *function, const char *name) {
    if (name == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the name is null", function);
    if (name[0] == '\0' || strchr(name, '=') != NULL) {
        qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: \"%s\" isn't a variable name (it's empty or contains =)", function, name);
    }
}

QIQ_GUARDED_VOID(qiq_stdlib_setenv, (const char *name, const char *value), (name, value)) {
    qiq_check_variable_name("setenv", name);
    if (value == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "setenv: the value is null; unsetenv removes a variable");
    if (setenv(name, value, 1) != 0) qiq_throw(QIQ_RUNTIME_EXCEPTION, "setenv: out of memory");
    // date() and its relatives read TZ through the C library.
    if (strcmp(name, "TZ") == 0) tzset();
}

QIQ_GUARDED_VOID(qiq_stdlib_unsetenv, (const char *name), (name)) {
    qiq_check_variable_name("unsetenv", name);
    unsetenv(name);
    if (strcmp(name, "TZ") == 0) tzset();
}

int64_t qiq_stdlib_getpid(void) {
    return (int64_t)getpid();
}

// getenv(name): the variable's value, or null when it isn't set.
QIQ_GUARDED(char *, qiq_stdlib_getenv, NULL, (const char *name), (name)) {
    if (name == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "getenv: the name is null");
    const char *value = getenv(name);
    if (value == NULL) return NULL;
    if (!qiq_valid_utf8((const unsigned char *)value)) {
        qiq_throwf(QIQ_INVALID_UTF8_EXCEPTION, "environment variable %s is not valid UTF-8", name);
    }
    return qiq_string_from(value, strlen(value));
}

// ---------------------------------------------------------------------------
// The CPU a program was built for
//
// `qiq build --cpu x86-64-v3` (or v2, v4) lets LLVM use that level's
// instructions, such as AVX2. On a CPU without them the program would die of
// SIGILL with no explanation, so this checks first, as Go does for GOAMD64.
// It runs before main, from musl's start-up code, and is compiled for
// baseline x86-64 like musl itself (src/qiq.rs leaves its target attributes
// alone), so nothing before it uses the newer instructions. qiq defines
// qiq_cpu_level in every program: 1 for the baseline, 2 to 4 for v2 to v4,
// and 0 for --cpu native (built for the machine it's built on: no check).

extern const int32_t qiq_cpu_level;

// x86-64 only: arm64 programs are built for the baseline or the machine
// itself (--cpu native), so there's nothing to check.
#if defined(__x86_64__)
static void qiq_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t registers[4]) {
    __asm__ volatile("cpuid" : "=a"(registers[0]), "=b"(registers[1]), "=c"(registers[2]), "=d"(registers[3]) : "a"(leaf), "c"(subleaf));
}

// The state the operating system saves on a context switch (XCR0): the
// AVX and AVX-512 registers are only usable when it saves them.
static uint64_t qiq_saved_state(void) {
    uint32_t low, high;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    return ((uint64_t)high << 32) | low;
}

#define QIQ_BIT(value, bit) (((value) >> (bit)) & 1u)

// The highest x86-64 level (1 to 4) this CPU supports, as the psABI
// defines the levels.
static int qiq_supported_level(void) {
    uint32_t basic[4], leaf1[4], leaf7[4] = {0, 0, 0, 0}, extended[4] = {0, 0, 0, 0};
    qiq_cpuid(0, 0, basic);
    qiq_cpuid(1, 0, leaf1);
    if (basic[0] >= 7) qiq_cpuid(7, 0, leaf7);
    uint32_t highest_extended[4];
    qiq_cpuid(0x80000000u, 0, highest_extended);
    if (highest_extended[0] >= 0x80000001u) qiq_cpuid(0x80000001u, 0, extended);
    uint32_t ecx = leaf1[2], ebx7 = leaf7[1], ecx_extended = extended[2];
    // v2: CMPXCHG16B, LAHF/SAHF, POPCNT, SSE3, SSE4.1, SSE4.2, SSSE3.
    bool v2 = QIQ_BIT(ecx, 13) && QIQ_BIT(ecx_extended, 0) && QIQ_BIT(ecx, 23) && QIQ_BIT(ecx, 0) && QIQ_BIT(ecx, 19) &&
              QIQ_BIT(ecx, 20) && QIQ_BIT(ecx, 9);
    if (!v2) return 1;
    // v3: AVX, AVX2, BMI1, BMI2, F16C, FMA, LZCNT, MOVBE, and XSAVE, with
    // the AVX state saved by the operating system.
    bool osxsave = QIQ_BIT(ecx, 27);
    bool v3 = QIQ_BIT(ecx, 28) && QIQ_BIT(ebx7, 5) && QIQ_BIT(ebx7, 3) && QIQ_BIT(ebx7, 8) && QIQ_BIT(ecx, 29) &&
              QIQ_BIT(ecx, 12) && QIQ_BIT(ecx_extended, 5) && QIQ_BIT(ecx, 22) && osxsave && (qiq_saved_state() & 0x6) == 0x6;
    if (!v3) return 2;
    // v4: AVX-512 F, BW, CD, DQ, and VL, with their state saved.
    bool v4 = QIQ_BIT(ebx7, 16) && QIQ_BIT(ebx7, 30) && QIQ_BIT(ebx7, 28) && QIQ_BIT(ebx7, 17) && QIQ_BIT(ebx7, 31) &&
              (qiq_saved_state() & 0xe6) == 0xe6;
    return v4 ? 4 : 3;
}

__attribute__((constructor)) static void qiq_check_cpu(void) {
    int32_t level = qiq_cpu_level;
    if (level <= 1) return;
    int supported = qiq_supported_level();
    if (supported >= level) return;
    // With write rather than printf, which would add its code to every
    // program built for a higher level.
    char message[] = "this program was built for x86-64-vN CPUs (qiq build --cpu x86-64-vN), and this one is "
                     "x86-64-vM; build it with --cpu x86-64-vM or lower to run it here\n";
    for (char *at = message; *at; at++) {
        if (at[0] == 'v' && at[1] == 'N') at[1] = (char)('0' + level);
        if (at[0] == 'v' && at[1] == 'M') at[1] = (char)('0' + supported);
    }
    ssize_t ignored = write(2, message, strlen(message));
    (void)ignored;
    _exit(1);
}
#endif
