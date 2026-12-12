# Header-only library; these targets build and run the tests and benchmarks.
CXX      ?= g++
CXXFLAGS ?= -std=c++20 -O2 -march=native -Wall -Wextra
INC      := -Iinclude
BUILD    := build

.PHONY: all test test-exhaustive sanitize bench bench-clang data tables clean

all: test

$(BUILD):
	mkdir -p $(BUILD)

tables:  ## regenerate include/sfio/tables.hpp (and re-verify the logarithm approximations)
	python3 tools/gen_tables.py

tests/data/parse_vectors.txt:
	python3 tools/gen_parse_vectors.py

data:  ## download the real-world benchmark datasets
	sh tools/fetch_data.sh

$(BUILD)/test_print: tests/test_print.cpp include/sfio/*.hpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(INC) $< -o $@ -pthread

$(BUILD)/test_parse: tests/test_parse.cpp include/sfio/*.hpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(INC) $< -o $@

test: $(BUILD)/test_print $(BUILD)/test_parse tests/data/parse_vectors.txt  ## quick suite (~1 minute)
	$(BUILD)/test_print digits
	$(BUILD)/test_print doubles 10000000
	$(BUILD)/test_print batch
	$(BUILD)/test_parse syntax
	$(BUILD)/test_parse vectors
	$(BUILD)/test_parse random 1000000

test-exhaustive: $(BUILD)/test_print  ## all 2^32 floats (a few minutes per core)
	$(BUILD)/test_print exhaustive-float

sanitize: tests/data/parse_vectors.txt | $(BUILD)  ## AddressSanitizer + UndefinedBehaviorSanitizer
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all $(INC) tests/test_print.cpp -o $(BUILD)/test_print_san -pthread
	$(CXX) -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all $(INC) tests/test_parse.cpp -o $(BUILD)/test_parse_san
	$(BUILD)/test_print_san doubles 1000000
	$(BUILD)/test_print_san batch 100003
	$(BUILD)/test_parse_san vectors
	$(BUILD)/test_parse_san random 100000

bench: | $(BUILD)  ## needs `make data` first
	$(CXX) -std=c++20 -O3 -march=native -DSFIO_STATS $(INC) bench/bench.cpp -o $(BUILD)/bench
	$(BUILD)/bench --reps 31

bench-clang: | $(BUILD)  ## Clang with LLVM's libc++
	clang++ -std=c++20 -O3 -march=native -stdlib=libc++ $(INC) bench/bench.cpp -o $(BUILD)/bench_clang
	$(BUILD)/bench_clang --reps 31

clean:
	rm -rf $(BUILD)
