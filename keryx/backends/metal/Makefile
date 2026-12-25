# Keryx Metal backend build (Batch 1).
# No Xcode needed: kernels compile at runtime from kernels.metal.
# If the metal tool IS available (full Xcode), make metallib builds a
# production default.metallib that the host prefers automatically.

CXX      = clang++
CXXFLAGS = -O3 -std=c++17 -Wall -Wextra -Wno-unused-parameter
FRAMEWORKS = -framework Metal -framework Foundation -framework Accelerate -framework MetalPerformanceShaders

all: bench_metal

bench_metal: bench_metal.mm kx_metal.mm kx_metal.h kernels.metal
	$(CXX) $(CXXFLAGS) bench_metal.mm kx_metal.mm -o bench_metal $(FRAMEWORKS)

test: bench_metal
	KX_METAL_SOURCE="$(CURDIR)/kernels.metal" ./bench_metal --quick

run: bench_metal
	KX_METAL_SOURCE="$(CURDIR)/kernels.metal" ./bench_metal

metallib: kernels.metal
	@if xcrun -f metal >/dev/null 2>&1; then \
	  xcrun -sdk macosx metal -c kernels.metal -o kernels.air && \
	  xcrun -sdk macosx metallib kernels.air -o default.metallib && \
	  echo built default.metallib; \
	else \
	  echo metal tool not found - runtime source mode stays active; \
	fi

clean:
	rm -f bench_metal kernels.air default.metallib

.PHONY: all test run metallib clean
