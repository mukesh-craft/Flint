// JSON oracle harness for tests/test_json_flint.sh: decodes the file named
// by argv[1] with the C serial parser (runtime/flint_serial.c:
// flint_json_decode) and prints its pretty re-encode. Exit 1 + "ERR" on
// parse failure. The Flint side (std/json.fl json_parse + value_encode)
// must agree semantically; the gate compares parsed structures, not text.
#include <stdio.h>
#include <stdlib.h>

char* flint_json_decode(const char* input);

static char* read_all(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* b = malloc(n + 1);
    if (fread(b, 1, n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
    fclose(f);
    b[n] = '\0';
    return b;
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    char* text = read_all(argv[1]);
    if (!text) return 2;
    char* out = flint_json_decode(text);
    if (!out) { printf("ERR\n"); return 1; }
    printf("%s\n", out);
    free(out);
    free(text);
    return 0;
}
