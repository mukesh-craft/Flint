#include "flint_value.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    if (argc < 3) return 2;
    char* text = read_all(argv[2]);
    if (!text) return 2;
    FlintParseError e = {0, 0, NULL};
    FlintValue* d = NULL;
    if (strcmp(argv[1], "toml") == 0) d = flint_toml_parse(text, &e);
    else if (strcmp(argv[1], "yaml") == 0) d = flint_yaml_parse(text, &e);
    else return 2;
    if (!d) { printf("ERR %s\n", e.msg ? e.msg : "?"); return 1; }
    char* enc = flint_value_encode(d, 0);
    printf("OK %s\n", enc ? enc : "(null)");
    free(enc);
    flint_value_free(d);
    free(text);
    return 0;
}
