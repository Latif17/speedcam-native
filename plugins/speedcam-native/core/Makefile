CC ?= cc
CFLAGS_COMMON := -std=c11 -O2 -Wall -Wextra -Werror -pedantic -I.
LDFLAGS := -lm
BUILD_DIR ?= .

LIB_SRCS := sha256.c crc32.c tsic.c tcdb_reader.c route_corridor.c speedcam_engine.c layout.c pb_wire.c
ifeq ($(BUILD_DIR),.)
LIB_OBJS := $(LIB_SRCS:.c=.o)
LIB_OUT  := libspeedcam_core.a
INSPECT_BIN := tcdb_inspect
TEST_BIN := test_core
TEST_RUN := ./test_core
ASAN_BIN := test_core_asan
ASAN_RUN := ./test_core_asan
else
LIB_OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(LIB_SRCS))
LIB_OUT  := $(BUILD_DIR)/libspeedcam_core.a
INSPECT_BIN := $(BUILD_DIR)/tcdb_inspect
TEST_BIN := $(BUILD_DIR)/test_core
TEST_RUN := $(BUILD_DIR)/test_core
ASAN_BIN := $(BUILD_DIR)/test_core_asan
ASAN_RUN := $(BUILD_DIR)/test_core_asan
endif

TEST_SRC := ../../../tests/speedcam_native/core/test_core.c

.PHONY: all clean clean-host clean-arm distclean test asan arm

all: $(LIB_OUT) $(INSPECT_BIN) $(TEST_BIN)

ifeq ($(BUILD_DIR),.)
%.o: %.c
	$(CC) $(CFLAGS_COMMON) -c $< -o $@
else
$(BUILD_DIR)/%.o: %.c
	mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS_COMMON) -c $< -o $@
endif

$(LIB_OUT): $(LIB_OBJS)
	mkdir -p $(BUILD_DIR)
	$(AR) rcs $@ $(LIB_OBJS)

$(INSPECT_BIN): tcdb_inspect.c $(LIB_OUT)
	mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS_COMMON) tcdb_inspect.c $(LIB_OUT) $(LDFLAGS) -o $@

$(TEST_BIN): $(TEST_SRC) $(LIB_OUT)
	mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS_COMMON) -I. $(TEST_SRC) $(LIB_OUT) $(LDFLAGS) -o $@

test: $(TEST_BIN)
	$(TEST_RUN)

asan:
	mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS_COMMON) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
		$(LIB_SRCS) $(TEST_SRC) $(LDFLAGS) -o $(ASAN_BIN)
	$(ASAN_RUN)

arm:
	@if command -v arm-linux-gnueabihf-gcc >/dev/null 2>&1; then \
		mkdir -p build-arm; \
		for f in $(LIB_SRCS); do \
			arm-linux-gnueabihf-gcc -std=c11 -O2 -Wall -Wextra -Werror -pedantic \
				-mcpu=cortex-a9 -mfpu=vfpv3-d16 -mfloat-abi=hard -mthumb -fPIC \
				-c $$f -o build-arm/$${f%.c}.o || exit 1; \
		done; \
		arm-linux-gnueabihf-ar rcs build-arm/$(LIB_OUT) build-arm/*.o; \
		echo "Built ARMv7-A build-arm/$(LIB_OUT)"; \
	elif command -v docker >/dev/null 2>&1 && docker image inspect tesla-gcc7-armhf:18.04 >/dev/null 2>&1; then \
		mkdir -p build-arm; \
		docker run --rm -v "$(CURDIR):/src" -w /src tesla-gcc7-armhf:18.04 sh -c '\
			ARM_CC=$$(command -v arm-linux-gnueabihf-gcc-7 || command -v arm-linux-gnueabihf-gcc); \
			for f in $(LIB_SRCS); do \
				$$ARM_CC -std=c11 -O2 -Wall -Wextra -Werror -pedantic \
					-mcpu=cortex-a9 -mfpu=vfpv3-d16 -mfloat-abi=hard -mthumb -fPIC \
					-c $$f -o build-arm/$${f%.c}.o || exit 1; \
			done && \
			arm-linux-gnueabihf-ar rcs build-arm/$(LIB_OUT) build-arm/*.o'; \
	else \
		echo "ERROR: neither arm-linux-gnueabihf-gcc nor Docker image tesla-gcc7-armhf:18.04 is available." >&2; \
		exit 1; \
	fi

clean-host:
	rm -f $(LIB_OBJS) $(LIB_OUT) $(INSPECT_BIN) $(TEST_BIN) $(ASAN_BIN)
	rm -rf $(ASAN_BIN).dSYM

clean-arm:
	rm -rf build-arm

clean: clean-host

distclean: clean-host clean-arm
