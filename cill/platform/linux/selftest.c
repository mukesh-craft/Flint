// C-only driver for the Linux adapter self-test (no Swift).
#include "adapter.h"
int main(void) { return cill_platform_selftest(); }
