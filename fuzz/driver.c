// libFuzzer's entry points for the targets in targets.qiq (see run.py). The
// program's main, renamed qiq_fuzz_main, runs once first, to set up what
// its top level sets up; then each input goes, as a string or a byte[], to
// the target that QIQ_FUZZ_TARGET names. A target catches what it expects
// and exits through __fuzz_fail otherwise, so an exception that still gets
// here is a bug in the target itself.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "qiq_runtime.h"

int qiq_fuzz_main(int argc, char **argv);
void *qiq_array_create(int64_t count, int64_t element_size, int references);

void fuzz_json(void *input);
void fuzz_csv(void *input);
void fuzz_url(void *input);
void fuzz_datetime(void *input);
void fuzz_base64(void *input);
void fuzz_gz(void *input);
void fuzz_pem(void *input);
void fuzz_decrypt(void *input);

typedef struct {
    const char *name;
    void (*run)(void *input);
    bool bytes;  // a byte[]; else a string, so only UTF-8 text without NUL
} Target;

static const Target qiq_targets[] = {
    {"json", fuzz_json, false},         {"csv", fuzz_csv, false},   {"url", fuzz_url, false},
    {"datetime", fuzz_datetime, false}, {"base64", fuzz_base64, false}, {"gz", fuzz_gz, true},
    {"pem", fuzz_pem, false},           {"decrypt", fuzz_decrypt, true},
};

static const Target *qiq_target = NULL;

int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc;
    (void)argv;
    const char *name = getenv("QIQ_FUZZ_TARGET");
    for (size_t i = 0; name != NULL && i < sizeof qiq_targets / sizeof qiq_targets[0]; i++) {
        if (strcmp(qiq_targets[i].name, name) == 0) qiq_target = &qiq_targets[i];
    }
    if (qiq_target == NULL) {
        fprintf(stderr, "set QIQ_FUZZ_TARGET to one of:");
        for (size_t i = 0; i < sizeof qiq_targets / sizeof qiq_targets[0]; i++) fprintf(stderr, " %s", qiq_targets[i].name);
        fprintf(stderr, "\n");
        exit(2);
    }
    char *arguments[] = {"fuzz", NULL};
    qiq_fuzz_main(1, arguments);
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    void *input;
    if (qiq_target->bytes) {
        input = qiq_array_create((int64_t)size, 1, 0);
        if (size > 0) memcpy(QIQ_ARRAY_DATA(input), data, size);
    } else {
        // Not a string qiq could hold: -1 keeps it out of the corpus.
        if (!qiq_is_utf8_text(data, size)) return -1;
        input = qiq_string_from((const char *)data, size);
    }
    qiq_target->run(input);
    if (qiq_pending_exception != NULL) {
        fprintf(stderr, "fuzz: an exception escaped fuzz_%s\n", qiq_target->name);
        abort();
    }
    qiq_release(input);
    return 0;
}
