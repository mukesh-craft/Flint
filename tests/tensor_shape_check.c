#include "flint_tensor.h"
#include <assert.h>
#include <unistd.h>

// Link only the tensor and BLAS runtime objects for this C API test.
void flint_panic(const char* message) {
    fprintf(stderr, "%s\n", message);
    abort();
}

static void check_constructor_and_reshape(void) {
    int64_t negative[] = {-1, -1};
    int64_t empty_negative[] = {0, -1};
    assert(!flt_create(-1, NULL));
    assert(!flt_create(1, NULL));
    assert(!flt_create(INT64_MAX, negative));
    assert(!flt_create(2, negative));
    assert(!flt_empty(2, empty_negative, 1));
    assert(!flt_create_2d(INT64_MAX, 2));
    assert(!flt_create_1d(INT64_MAX / (int64_t)sizeof(double) + 1));
    assert(!flt_create_f32_1d(INT64_MAX / (int64_t)sizeof(float) + 1));

    void* scalar = flt_create(0, NULL);
    assert(scalar && flt_size(scalar) == 1);
    assert(!flt_reshape(scalar, -1, NULL));
    assert(!flt_reshape(scalar, 2, negative));
    flt_set(scalar, 0, 7);
    int64_t one[] = {1};
    void* vector = flt_reshape(scalar, 1, one);
    assert(vector && flt_get(vector, 0) == 7);
    flt_destroy(vector);
    flt_destroy(scalar);

    void* matrix = flt_create_f32_2d(2, 3);
    for (int64_t i = 0; i < 6; i++) flt_set(matrix, i, (double)i);
    void* transposed = flt_transpose(matrix, 0, 1);
    void* copy = flt_to_f32(transposed);
    assert(copy && flt_size(copy) == 6 && flt_shape(copy, 0) == 3);
    const double expected[] = {0, 3, 1, 4, 2, 5};
    for (int64_t i = 0; i < 6; i++) assert(flt_get(copy, i) == expected[i]);
    flt_destroy(copy);
    flt_destroy(transposed);
    flt_destroy(matrix);
}

static void check_empty_and_matmul(void) {
    void* empty = flt_create_f32_3d(0, INT64_MAX, INT64_MAX);
    assert(empty && flt_size(empty) == 0 && flt_bytes(empty) == 0);
    void* transposed = flt_transpose(empty, 0, 2);
    assert(transposed && flt_shape(transposed, 2) == 0);
    int64_t zero[] = {0};
    void* vector = flt_reshape(transposed, 1, zero);
    void* one = flt_create_f32_1d(1);
    void* sum = flt_add_tt(vector, one);
    assert(sum && flt_size(sum) == 0);
    flt_destroy(sum);
    flt_destroy(one);
    flt_destroy(vector);
    flt_destroy(transposed);
    flt_destroy(empty);

    void* a = flt_create_2d(INT64_MAX, 0);
    void* b = flt_create_2d(0, 2);
    assert(a && b);
    assert(!flt_matmul(a, b));
    assert(!flt_matmul_blas(a, b));
    ag_track_tensor(a);
    assert(!ag_matmul(a, b));
    ag_cleanup();
    flt_destroy(a);
    flt_destroy(b);

    a = flt_create_f32_2d(2, 0);
    b = flt_create_2d(0, 3);
    void* out = flt_matmul(a, b);
    assert(out && !flt_is_f32(out) && flt_size(out) == 6 && flt_sum(out) == 0);
    flt_destroy(out);
    flt_destroy(a);
    flt_destroy(b);
}

static void check_checkpoint(void) {
    char path[] = "/tmp/flint-tensor-shape-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);

    void* a = flt_create_2d(1, 2);
    void* b = flt_create_f32_1d(1);
    flt_fill(a, 5);
    flt_fill(b, 3);
    assert(flt_weights_save(path, a, 0));
    assert(flt_weights_save(path, b, 1));
    assert(flt_weights_count(path) == 2);
    void* loaded = flt_weights_load(path, 1);
    assert(loaded && flt_is_f32(loaded) && flt_get(loaded, 0) == 3);
    flt_destroy(loaded);

    FILE* fp = fopen(path, "ab");
    assert(fp);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long valid_end = ftell(fp);
    assert(valid_end >= 0);
    const uint16_t record[] = {0, 2}; // f64, rank two
    const int64_t dims[] = {INT64_MAX, 2};
    assert(fwrite(record, sizeof(*record), 2, fp) == 2);
    assert(fwrite(dims, sizeof(*dims), 2, fp) == 2);
    assert(fclose(fp) == 0);
    assert(flt_weights_count(path) == 2);
    assert(!flt_weights_load(path, 2));
    assert(!flt_weights_load(path, 3));

    assert(truncate(path, valid_end) == 0);
    fp = fopen(path, "ab");
    assert(fp);
    const int64_t small[] = {1, 2};
    assert(fwrite(record, sizeof(*record), 2, fp) == 2);
    assert(fwrite(small, sizeof(*small), 2, fp) == 2);
    assert(fclose(fp) == 0);
    assert(flt_weights_count(path) == 2);
    assert(!flt_weights_load(path, 2));
    unlink(path);
    flt_destroy(a);
    flt_destroy(b);
}

int main(void) {
    check_constructor_and_reshape();
    check_empty_and_matmul();
    check_checkpoint();
    puts("tensor shape checks passed");
    return 0;
}
