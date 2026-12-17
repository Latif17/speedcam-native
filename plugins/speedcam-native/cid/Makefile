CC ?= cc
CXX ?= c++

CORE_DIR := ../core
CFLAGS_COMMON := -std=c11 -O2 -Wall -Wextra -Werror -pedantic -I. -I$(CORE_DIR)
CXXFLAGS_COMMON := -std=c++11 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -I. -I$(CORE_DIR)
ARM_FLAGS := -mcpu=cortex-a9 -mfpu=vfpv3-d16 -mfloat-abi=hard -mthumb -fPIC

CORE_SRCS := \
	$(CORE_DIR)/sha256.c \
	$(CORE_DIR)/crc32.c \
	$(CORE_DIR)/tsic.c \
	$(CORE_DIR)/tcdb_reader.c \
	$(CORE_DIR)/route_corridor.c \
	$(CORE_DIR)/speedcam_engine.c \
	$(CORE_DIR)/layout.c

CID_C_SRCS := render_shadow.c cid_udp.c nav_audio_chime.c
CID_CXX_SRCS := qtcar_syms.cpp speedcam_cid.cpp
TEST_SRC := ../../../tests/speedcam_native/cid/test_cid_host.c
BUILD_DIR ?= .

ifeq ($(BUILD_DIR),.)
TEST_BIN := test_cid_host
TEST_RUN := ./test_cid_host
HOST_OBJ_PREFIX := build-host
else
TEST_BIN := $(BUILD_DIR)/test_cid_host
TEST_RUN := $(BUILD_DIR)/test_cid_host
HOST_OBJ_PREFIX := $(BUILD_DIR)/build-host
endif

.PHONY: all clean clean-host clean-arm distclean test syntax arm assets

all: assets syntax $(TEST_BIN)

assets:
	python3 gen_assets.py

syntax:
	$(CXX) $(CXXFLAGS_COMMON) -fsyntax-only qtcar_syms.cpp speedcam_cid.cpp

$(TEST_BIN): $(TEST_SRC) $(CID_C_SRCS) qtcar_syms.cpp $(CORE_SRCS)
	mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS_COMMON) -c render_shadow.c -o $(HOST_OBJ_PREFIX)-render_shadow.o
	$(CC) $(CFLAGS_COMMON) -c cid_udp.c -o $(HOST_OBJ_PREFIX)-cid_udp.o
	$(CC) $(CFLAGS_COMMON) -c nav_audio_chime.c -o $(HOST_OBJ_PREFIX)-nav_audio_chime.o
	$(CXX) $(CXXFLAGS_COMMON) -c qtcar_syms.cpp -o $(HOST_OBJ_PREFIX)-qtcar_syms.o
	$(CC) $(CFLAGS_COMMON) -c $(TEST_SRC) -o $(HOST_OBJ_PREFIX)-test.o
	for f in sha256 crc32 tsic tcdb_reader route_corridor speedcam_engine layout; do \
		$(CC) $(CFLAGS_COMMON) -c $(CORE_DIR)/$$f.c -o $(HOST_OBJ_PREFIX)-$$f.o || exit 1; \
	done
	$(CXX) -o $@ $(HOST_OBJ_PREFIX)-*.o -lpthread -ldl -lm

test: $(TEST_BIN)
	$(TEST_RUN)

arm:
	@if command -v arm-linux-gnueabihf-g++ >/dev/null 2>&1; then \
		mkdir -p build-arm; \
		for f in sha256 crc32 tsic tcdb_reader route_corridor speedcam_engine layout; do \
			arm-linux-gnueabihf-gcc -std=c11 -O2 -Wall -Wextra -Werror $(ARM_FLAGS) -I. -I$(CORE_DIR) \
				-c $(CORE_DIR)/$$f.c -o build-arm/$$f.o || exit 1; \
		done; \
		arm-linux-gnueabihf-gcc -std=c11 -O2 -Wall -Wextra -Werror $(ARM_FLAGS) -I. -I$(CORE_DIR) \
			-c render_shadow.c -o build-arm/render_shadow.o || exit 1; \
		arm-linux-gnueabihf-gcc -std=c11 -O2 -Wall -Wextra -Werror $(ARM_FLAGS) -I. -I$(CORE_DIR) \
			-c cid_udp.c -o build-arm/cid_udp.o || exit 1; \
		arm-linux-gnueabihf-gcc -std=c11 -O2 -Wall -Wextra -Werror $(ARM_FLAGS) -I. -I$(CORE_DIR) \
			-c nav_audio_chime.c -o build-arm/nav_audio_chime.o || exit 1; \
		arm-linux-gnueabihf-g++ -std=c++11 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -D_GLIBCXX_USE_CXX11_ABI=1 $(ARM_FLAGS) -I. -I$(CORE_DIR) \
			-c qtcar_syms.cpp -o build-arm/qtcar_syms.o || exit 1; \
		arm-linux-gnueabihf-g++ -std=c++11 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -D_GLIBCXX_USE_CXX11_ABI=1 $(ARM_FLAGS) -I. -I$(CORE_DIR) \
			-c speedcam_cid.cpp -o build-arm/speedcam_cid.o || exit 1; \
		arm-linux-gnueabihf-g++ -shared -fPIC -o build-arm/libspeedcam_cid.so build-arm/*.o -lpthread -ldl -lm; \
		echo "Built ARMv7-A build-arm/libspeedcam_cid.so"; \
	elif command -v docker >/dev/null 2>&1 && docker image inspect tesla-gcc7-armhf:18.04 >/dev/null 2>&1; then \
		mkdir -p build-arm; \
		docker run --rm -v "$(CURDIR)/..:/src" -w /src/cid tesla-gcc7-armhf:18.04 sh -c '\
			ARM_CC=$$(command -v arm-linux-gnueabihf-gcc-7 || command -v arm-linux-gnueabihf-gcc); \
			ARM_CXX=$$(command -v arm-linux-gnueabihf-g++-7 || command -v arm-linux-gnueabihf-g++); \
			for f in sha256 crc32 tsic tcdb_reader route_corridor speedcam_engine layout; do \
				$$ARM_CC -std=c11 -O2 -Wall -Wextra -Werror $(ARM_FLAGS) -I. -I../core \
					-c ../core/$$f.c -o build-arm/$$f.o || exit 1; \
			done && \
			$$ARM_CC -std=c11 -O2 -Wall -Wextra -Werror $(ARM_FLAGS) -I. -I../core \
				-c render_shadow.c -o build-arm/render_shadow.o && \
			$$ARM_CC -std=c11 -O2 -Wall -Wextra -Werror $(ARM_FLAGS) -I. -I../core \
				-c cid_udp.c -o build-arm/cid_udp.o && \
			$$ARM_CC -std=c11 -O2 -Wall -Wextra -Werror $(ARM_FLAGS) -I. -I../core \
				-c nav_audio_chime.c -o build-arm/nav_audio_chime.o && \
			$$ARM_CXX -std=c++11 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -D_GLIBCXX_USE_CXX11_ABI=1 $(ARM_FLAGS) -I. -I../core \
				-c qtcar_syms.cpp -o build-arm/qtcar_syms.o && \
			$$ARM_CXX -std=c++11 -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -D_GLIBCXX_USE_CXX11_ABI=1 $(ARM_FLAGS) -I. -I../core \
				-c speedcam_cid.cpp -o build-arm/speedcam_cid.o && \
			$$ARM_CC -shared -fPIC -o build-arm/libspeedcam_cid.so build-arm/*.o -lpthread -ldl -lm'; \
	else \
		echo "ERROR: neither arm-linux-gnueabihf-g++ nor Docker image tesla-gcc7-armhf:18.04 is available." >&2; \
		exit 1; \
	fi

clean-host:
	rm -f $(HOST_OBJ_PREFIX)-*.o $(TEST_BIN)

clean-arm:
	rm -rf build-arm

clean: clean-host

distclean: clean-host clean-arm
