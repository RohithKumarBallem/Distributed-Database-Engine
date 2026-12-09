LLVM_CONFIG ?= $(shell command -v llvm-config || ls /opt/homebrew/opt/llvm/bin/llvm-config /usr/lib/llvm-*/bin/llvm-config 2>/dev/null | tail -1)
CXX ?= clang++
OPT ?= -O3
CXXFLAGS = $(OPT) -g -std=c++17 -Wall -Wextra -Wpedantic -Iinclude -pthread
LLVM_CXXFLAGS := -isystem $(shell $(LLVM_CONFIG) --includedir) -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS
LLVM_LDFLAGS := $(shell $(LLVM_CONFIG) --ldflags --libs core orcjit native passes --system-libs) -Wl,-rpath,$(shell $(LLVM_CONFIG) --libdir)

BUILD := build
SRC := $(wildcard src/*.cpp)
OBJ := $(SRC:src/%.cpp=$(BUILD)/%.o)
HDR := $(wildcard include/ddb/*.hpp)

.DEFAULT_GOAL := all
all: $(BUILD)/ddb $(BUILD)/ddb_tests $(BUILD)/ddb_bench

$(BUILD):
	mkdir -p $@

# -fno-sanitize=function: that check reads a type signature placed before each callee,
# which JIT-compiled functions do not have.
asan:
	$(MAKE) BUILD=build/asan OPT="-O1 -fsanitize=address,undefined -fno-sanitize=function -fno-sanitize-recover=undefined" build/asan/ddb_tests
	./build/asan/ddb_tests

# only the JIT translation unit sees LLVM headers
$(BUILD)/jit.o: src/jit.cpp $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(LLVM_CXXFLAGS) -c $< -o $@

$(BUILD)/%.o: src/%.cpp $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/ddb: tools/ddb.cpp $(OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LLVM_LDFLAGS)
$(BUILD)/ddb_tests: tests/test_main.cpp $(OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LLVM_LDFLAGS)
$(BUILD)/ddb_bench: bench/bench.cpp $(OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LLVM_LDFLAGS)

test: $(BUILD)/ddb_tests
	./$(BUILD)/ddb_tests
bench: $(BUILD)/ddb_bench
	./$(BUILD)/ddb_bench
clean:
	rm -rf $(BUILD)
.PHONY: all test bench clean asan
