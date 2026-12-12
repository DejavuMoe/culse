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

# Release hardening. FORTIFY needs optimisation, so it is skipped for -O0 builds.
HARDEN_CFLAGS := -fstack-protector-strong -fPIE
ifneq ($(filter -O0,$(OPT)),-O0)
  HARDEN_CFLAGS += -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
endif
DEP_FLAGS := -MMD -MP
EXTRA_CFLAGS ?=

STRICT_CFLAGS := -std=c11 $(OPT) -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -fno-strict-aliasing -ffunction-sections -fdata-sections $(HARDEN_CFLAGS) $(EXTRA_CFLAGS)
VENDOR_CFLAGS := -std=c11 $(OPT) -Wall -Wextra -Wno-unused-parameter -Wno-shadow -Wno-pedantic -fno-strict-aliasing -ffunction-sections -fdata-sections

LDFLAGS_COMMON := -Wl,--gc-sections -Wl,-z,relro,-z,now
ifeq ($(STATIC),1)
  LDFLAGS_COMMON += -static-pie
else
  LDFLAGS_COMMON += -pie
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
  BASE_CPPFLAGS += $(shell $(PKG_CONFIG) --cflags mbedtls 2>/dev/null)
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

src_to_obj = $(patsubst src/%.c,$(1)/%.o,$(2))

COMMON_OBJS     := $(call src_to_obj,$(BUILD_DIR)/obj,$(COMMON_SRCS))
HUB_COMMON_OBJS := $(call src_to_obj,$(BUILD_DIR)/obj,$(HUB_COMMON_SRCS))
HUB_LIB_OBJS    := $(call src_to_obj,$(BUILD_DIR)/obj,$(HUB_LIB_SRCS))
ASSETS_OBJ      := $(call src_to_obj,$(BUILD_DIR)/obj,$(ASSETS_SRC))
AGENT_LIB_OBJS  := $(call src_to_obj,$(BUILD_DIR)/obj,$(AGENT_LIB_SRCS))
VENDOR_OBJS     := $(BUILD_DIR)/obj/vendor/yyjson.o $(BUILD_DIR)/obj/vendor/monocypher.o

HUB_OBJS := \
	$(call src_to_obj,$(BUILD_DIR)/obj,$(COMMON_SRCS) $(HUB_COMMON_SRCS) $(HUB_SRCS)) \
	$(VENDOR_OBJS)

AGENT_OBJS := \
	$(call src_to_obj,$(BUILD_DIR)/obj,$(COMMON_SRCS) $(AGENT_SRCS))

HUB_BIN   := $(BUILD_DIR)/culse-hub
AGENT_BIN := $(BUILD_DIR)/culse-agent

ASAN_DIR     := $(BUILD_DIR)/asan
ASAN_SAN     := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
ASAN_CFLAGS  := -std=c11 -O1 -g $(ASAN_SAN) -Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2
ASAN_LDFLAGS := -fsanitize=address,undefined

.PHONY: all clean test test-asan check-symbols static-alpine fuzz

all: $(HUB_BIN) $(AGENT_BIN)

$(BUILD_DIR)/obj/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(STRICT_CFLAGS) $(DEP_FLAGS) -c $< -o $@

$(BUILD_DIR)/obj/vendor/yyjson.o: third_party/yyjson/yyjson.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(VENDOR_CFLAGS) $(HARDEN_CFLAGS) $(DEP_FLAGS) -c $< -o $@

$(BUILD_DIR)/obj/vendor/monocypher.o: third_party/monocypher/monocypher.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(VENDOR_CFLAGS) $(HARDEN_CFLAGS) $(DEP_FLAGS) -c $< -o $@

$(HUB_BIN): $(HUB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS_COMMON) -o $@ $(HUB_OBJS) $(HUB_LIBS)

$(AGENT_BIN): $(AGENT_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(LDFLAGS_COMMON) -o $@ $(AGENT_OBJS) $(AGENT_LIBS)

check-symbols: $(AGENT_BIN)
	sh scripts/check_agent_symbols.sh $(AGENT_BIN) $(AGENT_OBJS)

# Test binaries link the objects built above instead of recompiling every source.
TEST_NAMES := test_common test_m1 test_m2 test_m3 test_contracts
TEST_BINS  := $(addprefix $(BUILD_DIR)/tests/,$(TEST_NAMES))
ASAN_BINS  := $(addprefix $(ASAN_DIR)/,$(TEST_NAMES))

# Objects each test links (mirrors what each test used to compile from source).
OBJS_test_common    := $(COMMON_OBJS) $(HUB_COMMON_OBJS) $(VENDOR_OBJS)
OBJS_test_m1        := $(COMMON_OBJS) $(HUB_COMMON_OBJS) $(BUILD_DIR)/obj/vendor/monocypher.o
OBJS_test_m2        := $(COMMON_OBJS) $(AGENT_LIB_OBJS)
OBJS_test_m3        := $(COMMON_OBJS) $(HUB_COMMON_OBJS) $(HUB_LIB_OBJS) $(ASSETS_OBJ) $(AGENT_LIB_OBJS) $(VENDOR_OBJS)
OBJS_test_contracts := $(OBJS_test_m3)

define TEST_RULES
$(BUILD_DIR)/tests/$(1): tests/$(1).c $$(OBJS_$(1))
	@mkdir -p $$(dir $$@)
	$$(CC) $$(BASE_CPPFLAGS) $$(STRICT_CFLAGS) $$(DEP_FLAGS) -o $$@ tests/$(1).c $$(OBJS_$(1)) $$(TEST_LIBS)
$(ASAN_DIR)/$(1): tests/$(1).c $$(patsubst $(BUILD_DIR)/obj/%,$(ASAN_DIR)/obj/%,$$(OBJS_$(1)))
	@mkdir -p $$(dir $$@)
	$$(CC) $$(BASE_CPPFLAGS) $$(ASAN_CFLAGS) $$(DEP_FLAGS) -o $$@ tests/$(1).c $$(patsubst $(BUILD_DIR)/obj/%,$(ASAN_DIR)/obj/%,$$(OBJS_$(1))) $$(ASAN_LDFLAGS) $$(TEST_LIBS)
endef
$(foreach t,$(TEST_NAMES),$(eval $(call TEST_RULES,$(t))))

$(ASAN_DIR)/obj/vendor/yyjson.o: third_party/yyjson/yyjson.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(VENDOR_CFLAGS) $(ASAN_SAN) $(DEP_FLAGS) -c $< -o $@

$(ASAN_DIR)/obj/vendor/monocypher.o: third_party/monocypher/monocypher.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(VENDOR_CFLAGS) $(ASAN_SAN) $(DEP_FLAGS) -c $< -o $@

$(ASAN_DIR)/obj/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(ASAN_CFLAGS) $(DEP_FLAGS) -c $< -o $@

test: $(HUB_BIN) $(AGENT_BIN) check-symbols $(TEST_BINS)
	$(BUILD_DIR)/tests/test_common
	$(BUILD_DIR)/tests/test_m1
	$(BUILD_DIR)/tests/test_m2
	$(BUILD_DIR)/tests/test_m3
	$(BUILD_DIR)/tests/test_contracts
	$(HUB_BIN) --version
	$(AGENT_BIN) --version
	$(AGENT_BIN) --once

test-asan: $(ASAN_BINS)
	$(ASAN_DIR)/test_common
	$(ASAN_DIR)/test_m1
	$(ASAN_DIR)/test_m2
	$(ASAN_DIR)/test_m3
	$(ASAN_DIR)/test_contracts

# Optional libFuzzer harnesses (needs clang); not part of the default gate.
# Run one for a while with: build/fuzz/fuzz_wire -max_total_time=60
FUZZ_CC ?= clang
FUZZ_FLAGS := -std=c11 -O1 -g -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer
fuzz:
	@mkdir -p $(BUILD_DIR)/fuzz
	$(FUZZ_CC) $(BASE_CPPFLAGS) $(FUZZ_FLAGS) -o $(BUILD_DIR)/fuzz/fuzz_wire \
		tests/fuzz/fuzz_wire.c $(COMMON_SRCS) $(TEST_LIBS)
	$(FUZZ_CC) $(BASE_CPPFLAGS) $(FUZZ_FLAGS) -o $(BUILD_DIR)/fuzz/fuzz_http_ws \
		tests/fuzz/fuzz_http_ws.c $(COMMON_SRCS) $(TEST_LIBS)

static-alpine:
	@mkdir -p $(DIST_DIR)
	docker build -f packaging/Dockerfile.alpine-build --output type=local,dest=$(DIST_DIR) .
	@ls -lh $(DIST_DIR)/culse-hub $(DIST_DIR)/culse-agent

clean:
	rm -rf $(BUILD_DIR) $(DIST_DIR)

-include $(shell find $(BUILD_DIR) -name '*.d' 2>/dev/null)
