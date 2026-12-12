CC ?= gcc
PKG_CONFIG ?= pkg-config

BUILD_DIR ?= build
DIST_DIR  ?= dist

# Feature detection (can be overridden: make HAVE_MBEDTLS=1 HAVE_MAXMINDDB=1)
HAVE_SQLITE3   ?= $(shell $(PKG_CONFIG) --exists sqlite3 2>/dev/null && echo 1 || echo 0)
HAVE_MBEDTLS   ?= $(shell $(PKG_CONFIG) --atleast-version=4.0.0 mbedtls 2>/dev/null && echo 1 || echo 0)
HAVE_MAXMINDDB ?= $(shell $(PKG_CONFIG) --exists libmaxminddb 2>/dev/null || test -f /usr/include/maxminddb.h && echo 1 || echo 0)

STATIC ?= 0
OPT    ?= -O2

BASE_CPPFLAGS := -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -Iinclude -Ithird_party/yyjson -Ithird_party/monocypher
BASE_CPPFLAGS += -DCULSE_HAVE_SQLITE3=$(HAVE_SQLITE3)
BASE_CPPFLAGS += -DCULSE_HAVE_MBEDTLS=$(HAVE_MBEDTLS)
BASE_CPPFLAGS += -DCULSE_HAVE_MAXMINDDB=$(HAVE_MAXMINDDB)

STRICT_CFLAGS := -std=c11 $(OPT) -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -fno-strict-aliasing -ffunction-sections -fdata-sections
VENDOR_CFLAGS := -std=c11 $(OPT) -Wall -Wextra -Wno-unused-parameter -Wno-shadow -Wno-pedantic -fno-strict-aliasing -ffunction-sections -fdata-sections

LDFLAGS_COMMON := -Wl,--gc-sections
ifeq ($(STATIC),1)
  LDFLAGS_COMMON += -static
endif

HUB_LIBS := -lpthread
AGENT_LIBS := -lpthread
TEST_LIBS := -lpthread

ifeq ($(HAVE_SQLITE3),1)
  SQLITE_LIBS := $(shell $(PKG_CONFIG) --libs sqlite3 2>/dev/null || echo -lsqlite3)
  HUB_LIBS += $(SQLITE_LIBS)
  TEST_LIBS += $(SQLITE_LIBS)
endif
ifeq ($(HAVE_MBEDTLS),1)
  MBED_LIBS := $(shell $(PKG_CONFIG) --libs $(if $(filter 1,$(STATIC)),--static) mbedtls mbedx509 tfpsacrypto 2>/dev/null || echo "-lmbedtls -lmbedx509 -ltfpsacrypto")
  HUB_LIBS += $(MBED_LIBS)
  AGENT_LIBS += $(MBED_LIBS)
  TEST_LIBS += $(MBED_LIBS)
endif
ifeq ($(HAVE_MAXMINDDB),1)
  MMDB_LIBS := $(shell $(PKG_CONFIG) --libs libmaxminddb 2>/dev/null || echo -lmaxminddb)
  HUB_LIBS += $(MMDB_LIBS)
  TEST_LIBS += $(MMDB_LIBS)
endif

# Shared between both Hub and Agent (minimal, zero JSON, zero Monocypher)
COMMON_SRCS := \
	src/common/log.c \
	src/common/util.c \
	src/common/wire.c \
	src/common/ws.c \
	src/common/http.c \
	src/common/net.c

# Hub-only common modules
HUB_COMMON_SRCS := \
	src/common/crypto.c \
	src/common/config.c

HUB_LIB_SRCS := \
	src/hub/geoip.c \
	src/hub/auth.c \
	src/hub/storage.c \
	src/hub/alerts.c \
	src/hub/fetch.c \
	src/hub/projection.c \
	src/hub/server.c \
	src/hub/http_routes.c \
	src/hub/http_admin.c

# Use generated embed_assets.c when present (M4+), else assets_stub.c
ASSETS_SRC := $(if $(wildcard src/hub/embed_assets.c),src/hub/embed_assets.c,src/hub/assets_stub.c)

HUB_SRCS := \
	$(HUB_LIB_SRCS) \
	$(ASSETS_SRC) \
	src/hub/main.c

AGENT_LIB_SRCS := \
	src/agent/collector.c \
	src/agent/tcping.c \
	src/agent/client.c

AGENT_SRCS := \
	$(AGENT_LIB_SRCS) \
	src/agent/main.c

HUB_OBJS := \
	$(patsubst src/%.c,$(BUILD_DIR)/obj/%.o,$(COMMON_SRCS) $(HUB_COMMON_SRCS) $(HUB_SRCS)) \
	$(BUILD_DIR)/obj/vendor/yyjson.o \
	$(BUILD_DIR)/obj/vendor/monocypher.o

AGENT_OBJS := \
	$(patsubst src/%.c,$(BUILD_DIR)/obj/%.o,$(COMMON_SRCS) $(AGENT_SRCS))

HUB_BIN   := $(BUILD_DIR)/culse-hub
AGENT_BIN := $(BUILD_DIR)/culse-agent

ASAN_CFLAGS  := -std=c11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2
ASAN_LDFLAGS := -fsanitize=address,undefined

.PHONY: all clean test test-asan check-symbols static-alpine

all: $(HUB_BIN) $(AGENT_BIN)

$(BUILD_DIR)/obj/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(STRICT_CFLAGS) -c $< -o $@

$(BUILD_DIR)/obj/vendor/yyjson.o: third_party/yyjson/yyjson.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(VENDOR_CFLAGS) -c $< -o $@

$(BUILD_DIR)/obj/vendor/monocypher.o: third_party/monocypher/monocypher.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(VENDOR_CFLAGS) -c $< -o $@

$(HUB_BIN): $(HUB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS_COMMON) -o $@ $(HUB_OBJS) $(HUB_LIBS)

$(AGENT_BIN): $(AGENT_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS_COMMON) -o $@ $(AGENT_OBJS) $(AGENT_LIBS)

check-symbols: $(AGENT_BIN)
	sh scripts/check_agent_symbols.sh $(AGENT_BIN) $(AGENT_OBJS)

test: $(HUB_BIN) $(AGENT_BIN) check-symbols
	@mkdir -p $(BUILD_DIR)/tests
	$(CC) $(BASE_CPPFLAGS) $(STRICT_CFLAGS) -o $(BUILD_DIR)/tests/test_common \
		tests/test_common.c $(COMMON_SRCS) $(HUB_COMMON_SRCS) \
		$(BUILD_DIR)/obj/vendor/yyjson.o $(BUILD_DIR)/obj/vendor/monocypher.o $(TEST_LIBS)
	$(CC) $(BASE_CPPFLAGS) $(STRICT_CFLAGS) -o $(BUILD_DIR)/tests/test_m1 \
		tests/test_m1.c $(COMMON_SRCS) $(HUB_COMMON_SRCS) \
		$(BUILD_DIR)/obj/vendor/monocypher.o $(TEST_LIBS)
	$(CC) $(BASE_CPPFLAGS) $(STRICT_CFLAGS) -o $(BUILD_DIR)/tests/test_m2 \
		tests/test_m2.c $(COMMON_SRCS) $(AGENT_LIB_SRCS) $(TEST_LIBS)
	$(CC) $(BASE_CPPFLAGS) $(STRICT_CFLAGS) -o $(BUILD_DIR)/tests/test_m3 \
		tests/test_m3.c $(COMMON_SRCS) $(HUB_COMMON_SRCS) $(HUB_LIB_SRCS) $(ASSETS_SRC) $(AGENT_LIB_SRCS) \
		$(BUILD_DIR)/obj/vendor/yyjson.o $(BUILD_DIR)/obj/vendor/monocypher.o $(TEST_LIBS)
	$(CC) $(BASE_CPPFLAGS) $(STRICT_CFLAGS) -o $(BUILD_DIR)/tests/test_contracts \
		tests/test_contracts.c $(COMMON_SRCS) $(HUB_COMMON_SRCS) $(HUB_LIB_SRCS) $(ASSETS_SRC) $(AGENT_LIB_SRCS) \
		$(BUILD_DIR)/obj/vendor/yyjson.o $(BUILD_DIR)/obj/vendor/monocypher.o $(TEST_LIBS)
	$(BUILD_DIR)/tests/test_common
	$(BUILD_DIR)/tests/test_m1
	$(BUILD_DIR)/tests/test_m2
	$(BUILD_DIR)/tests/test_m3
	$(BUILD_DIR)/tests/test_contracts
	$(HUB_BIN) --version
	$(AGENT_BIN) --version
	$(AGENT_BIN) --once

test-asan:
	@mkdir -p $(BUILD_DIR)/asan
	$(CC) $(BASE_CPPFLAGS) $(VENDOR_CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer \
		-c third_party/yyjson/yyjson.c -o $(BUILD_DIR)/asan/yyjson.o
	$(CC) $(BASE_CPPFLAGS) $(VENDOR_CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer \
		-c third_party/monocypher/monocypher.c -o $(BUILD_DIR)/asan/monocypher.o
	$(CC) $(BASE_CPPFLAGS) $(ASAN_CFLAGS) -o $(BUILD_DIR)/asan/test_common \
		tests/test_common.c $(COMMON_SRCS) $(HUB_COMMON_SRCS) \
		$(BUILD_DIR)/asan/yyjson.o $(BUILD_DIR)/asan/monocypher.o $(ASAN_LDFLAGS) $(TEST_LIBS)
	$(CC) $(BASE_CPPFLAGS) $(ASAN_CFLAGS) -o $(BUILD_DIR)/asan/test_m1 \
		tests/test_m1.c $(COMMON_SRCS) $(HUB_COMMON_SRCS) \
		$(BUILD_DIR)/asan/monocypher.o $(ASAN_LDFLAGS) $(TEST_LIBS)
	$(CC) $(BASE_CPPFLAGS) $(ASAN_CFLAGS) -o $(BUILD_DIR)/asan/test_m2 \
		tests/test_m2.c $(COMMON_SRCS) $(AGENT_LIB_SRCS) $(ASAN_LDFLAGS) $(TEST_LIBS)
	$(CC) $(BASE_CPPFLAGS) $(ASAN_CFLAGS) -o $(BUILD_DIR)/asan/test_m3 \
		tests/test_m3.c $(COMMON_SRCS) $(HUB_COMMON_SRCS) $(HUB_LIB_SRCS) $(ASSETS_SRC) $(AGENT_LIB_SRCS) \
		$(BUILD_DIR)/asan/yyjson.o $(BUILD_DIR)/asan/monocypher.o $(ASAN_LDFLAGS) $(TEST_LIBS)
	$(CC) $(BASE_CPPFLAGS) $(ASAN_CFLAGS) -o $(BUILD_DIR)/asan/test_contracts \
		tests/test_contracts.c $(COMMON_SRCS) $(HUB_COMMON_SRCS) $(HUB_LIB_SRCS) $(ASSETS_SRC) $(AGENT_LIB_SRCS) \
		$(BUILD_DIR)/asan/yyjson.o $(BUILD_DIR)/asan/monocypher.o $(ASAN_LDFLAGS) $(TEST_LIBS)
	$(BUILD_DIR)/asan/test_common
	$(BUILD_DIR)/asan/test_m1
	$(BUILD_DIR)/asan/test_m2
	$(BUILD_DIR)/asan/test_m3
	$(BUILD_DIR)/asan/test_contracts

static-alpine:
	@mkdir -p $(DIST_DIR)
	docker build -f packaging/Dockerfile.alpine-build --output type=local,dest=$(DIST_DIR) .
	@ls -lh $(DIST_DIR)/culse-hub $(DIST_DIR)/culse-agent

clean:
	rm -rf $(BUILD_DIR) $(DIST_DIR)
