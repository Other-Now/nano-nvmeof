# nano-nvmeof.  `make` builds the target and unit tests; `make test` runs them,
# also under ASan+UBSan; `make fuzz` needs clang with libFuzzer (CLANG=...).
CXX      ?= g++
CXXFLAGS ?= -O2 -g -std=c++17 -Wall -Wextra -Wshadow -Werror
CLANG    ?= clang++
SRC      := src/pdu.cpp src/target.cpp src/backend.cpp
HDR      := $(wildcard src/*.h)
B        := build

all: $(B)/nano-nvmeof $(B)/unit

$(B)/nano-nvmeof: $(SRC) src/main.cpp $(HDR)
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) $(SRC) src/main.cpp -o $@ -pthread

# Fully static copy for the test guest (no libc in the initramfs).
$(B)/nano-nvmeof-static: $(SRC) src/main.cpp $(HDR)
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) -static $(SRC) src/main.cpp -o $@ -pthread

$(B)/unit: $(SRC) tests/unit.cpp $(HDR)
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) $(SRC) tests/unit.cpp -o $@ -pthread

$(B)/unit-asan: $(SRC) tests/unit.cpp $(HDR)
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all $(SRC) tests/unit.cpp -o $@ -pthread

test: $(B)/unit $(B)/unit-asan
	$(B)/unit
	$(B)/unit-asan

$(B)/fuzz_queue: $(SRC) fuzz/fuzz_queue.cpp $(HDR)
	@mkdir -p $(B)
	$(CLANG) -O1 -g -std=c++17 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all $(SRC) fuzz/fuzz_queue.cpp -o $@

fuzz: $(B)/fuzz_queue $(B)/unit
	@mkdir -p $(B)/corpus
	$(B)/unit --corpus $(B)/corpus >/dev/null
	$(B)/fuzz_queue -max_total_time=$${FUZZ_SECONDS:-300} -max_len=70000 -print_final_stats=1 $(B)/corpus 2>&1 | tail -25

clean:
	rm -rf $(B)

.PHONY: all test fuzz clean
