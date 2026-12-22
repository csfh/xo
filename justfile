# Build the release binary (default)
default: build

# Compile the release binary: build/xo
build:
    make

# Compile with ASan/UBSan and debug info: build/debug/xo
debug:
    make debug

# Build and run the tests under the debug flags
test:
    make test

# Build and run xo, forwarding optional arguments (e.g. `just run version`)
[positional-arguments]
run *args: build
    ./build/xo "$@"

# Build release xo and run the cross-language benchmark suite
[positional-arguments]
bench *args: build
    python3 benchmarks/run.py "$@"

# Build all benchmark implementations and verify stdout parity
[positional-arguments]
bench-check *args: build
    python3 benchmarks/run.py --check-only "$@"

# Remove build artifacts
clean:
    make clean

# Clean and rebuild from scratch
rebuild: clean build
