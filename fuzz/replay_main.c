/*
 * replay_main.c: run a libFuzzer harness over its corpus without the libFuzzer runtime.
 *
 * Links with any fuzz/fuzz_<name>.c and calls LLVMFuzzerTestOneInput once per file named on the
 * command line. With the library and harness built under ASan + UBSan (by any compiler, gcc
 * included, at any word size) this memory-checks the parsers against the checked-in seeds where a
 * libFuzzer runtime is not available, e.g. a 32-bit build. See `make fuzz-replay`.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int main(int argc, char **argv) {
    int n = 0;
    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        if (!f) {
            fprintf(stderr, "replay: cannot open %s\n", argv[i]);
            return 1;
        }
        size_t cap = 4096, len = 0;
        uint8_t *buf = malloc(cap);
        if (!buf) { fclose(f); return 1; }
        for (;;) {
            if (len == cap) {
                if (cap > SIZE_MAX / 2) { free(buf); fclose(f); return 1; }
                uint8_t *nb = realloc(buf, cap * 2);
                if (!nb) { free(buf); fclose(f); return 1; }
                buf = nb;
                cap *= 2;
            }
            size_t got = fread(buf + len, 1, cap - len, f);
            len += got;
            if (got == 0) break;
        }
        int err = ferror(f);
        fclose(f);
        if (err) {
            free(buf);
            fprintf(stderr, "replay: cannot read %s\n", argv[i]);
            return 1;
        }
        LLVMFuzzerTestOneInput(buf, len);
        free(buf);
        n++;
    }
    printf("replayed %d inputs\n", n);
    return 0;
}
