CC ?= cc
CXX ?= c++
CLANGXX ?= clang++

CORE_DIR := ../core
CORE_SRCS := \
	$(CORE_DIR)/crc32.c \
	$(CORE_DIR)/tsic.c \
	$(CORE_DIR)/layout.c \
	$(CORE_DIR)/sha256.c \
	$(CORE_DIR)/tcdb_reader.c \
	$(CORE_DIR)/route_corridor.c \
	$(CORE_DIR)/speedcam_engine.c

HOST_TEST_SRC := ../../../tests/speedcam_native/ic/test_ic_host.c

CFLAGS_HOST := -std=c11 -O2 -Wall -Wextra -Werror -pedantic -I. -I$(CORE_DIR)
CXXFLAGS_SYNTAX := -std=c++11 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -I. -I$(CORE_DIR)
ARM_CFLAGS := -std=c11 -shared -fPIC -O2 -Wall -Wextra -Werror \
	-mcpu=cortex-a9 -mfpu=vfpv3-d16 -mfloat-abi=hard -mthumb
ARM_CXXFLAGS := -std=c++11 -shared -fPIC -O2 -Wall -Wextra -Werror \
	-mcpu=cortex-a9 -mfpu=vfpv3-d16 -mfloat-abi=hard -mthumb \
	-fno-exceptions -fno-rtti -D_GLIBCXX_USE_CXX11_ABI=1

BUILD_DIR ?= .
ifeq ($(BUILD_DIR),.)
TEST_BIN := test_ic_host
TEST_RUN := ./test_ic_host
else
TEST_BIN := $(BUILD_DIR)/test_ic_host
TEST_RUN := $(BUILD_DIR)/test_ic_host
endif

.PHONY: all assets syntax test arm clean clean-host clean-arm distclean

all: assets syntax $(TEST_BIN)

assets:
	python3 gen_ic_assets.py

syntax:
	$(CLANGXX) $(CXXFLAGS_SYNTAX) -fsyntax-only ic_syms.cpp speedcam_ic.cpp

$(TEST_BIN): $(HOST_TEST_SRC) ic_state.c ic_state.h $(CORE_SRCS)
	mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS_HOST) $(HOST_TEST_SRC) ic_state.c $(CORE_SRCS) -lm -o $@

test: $(TEST_BIN)
	$(TEST_RUN)

arm:
	@if command -v arm-linux-gnueabihf-g++ >/dev/null 2>&1 && command -v arm-linux-gnueabihf-gcc >/dev/null 2>&1; then \
		mkdir -p build-arm; \
		for f in $(CORE_SRCS) ic_state.c; do \
			b=$$(basename $$f .c); \
			arm-linux-gnueabihf-gcc $(ARM_CFLAGS) -I. -I$(CORE_DIR) -c $$f -o build-arm/$$b.o || exit 1; \
		done; \
		arm-linux-gnueabihf-g++ $(ARM_CXXFLAGS) -I. -I$(CORE_DIR) -c ic_syms.cpp -o build-arm/ic_syms.o || exit 1; \
		arm-linux-gnueabihf-g++ $(ARM_CXXFLAGS) -I. -I$(CORE_DIR) -c speedcam_ic.cpp -o build-arm/speedcam_ic.o || exit 1; \
		arm-linux-gnueabihf-g++ -shared -fPIC -Wl,--no-undefined -o build-arm/libspeedcam_ic.so \
			build-arm/*.o -ldl -lm || exit 1; \
		echo "Built ARMv7-A build-arm/libspeedcam_ic.so"; \
	elif command -v docker >/dev/null 2>&1 && docker image inspect tesla-gcc7-armhf:18.04 >/dev/null 2>&1; then \
		mkdir -p build-arm; \
		docker run --rm -v "$(CURDIR)/..:/src" -w /src/ic tesla-gcc7-armhf:18.04 sh -c '\
			ARM_CC=$$(command -v arm-linux-gnueabihf-gcc-7 || command -v arm-linux-gnueabihf-gcc); \
			ARM_CXX=$$(command -v arm-linux-gnueabihf-g++-7 || command -v arm-linux-gnueabihf-g++); \
			for f in $(CORE_SRCS) ic_state.c; do \
				b=$$(basename $$f .c); \
				$$ARM_CC $(ARM_CFLAGS) -I. -I../core -c $$f -o build-arm/$$b.o || exit 1; \
			done && \
			$$ARM_CXX $(ARM_CXXFLAGS) -I. -I../core -c ic_syms.cpp -o build-arm/ic_syms.o && \
			$$ARM_CXX $(ARM_CXXFLAGS) -I. -I../core -c speedcam_ic.cpp -o build-arm/speedcam_ic.o && \
			$$ARM_CC -shared -fPIC -Wl,--no-undefined -o build-arm/libspeedcam_ic.so build-arm/*.o -ldl -lm'; \
	else \
		echo "ERROR: neither arm-linux-gnueabihf-g++ nor Docker image tesla-gcc7-armhf:18.04 is available." >&2; \
		exit 1; \
	fi

clean-host:
	rm -f $(TEST_BIN)

clean-arm:
	rm -rf build-arm

clean: clean-host

distclean: clean-host clean-arm
