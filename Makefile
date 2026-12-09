CC ?= gcc
BASE ?= -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -Iinclude -g -MMD
MODE ?= asan
ifeq ($(MODE),asan)
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
else ifeq ($(MODE),tsan)
SAN := -fsanitize=thread
else
SAN :=
endif
CFLAGS := $(BASE) $(SAN)
LDFLAGS := $(SAN)

SRCS := $(wildcard src/*.c)
OBJS := $(SRCS:src/%.c=build/$(MODE)/%.o)
TESTS := $(patsubst tests/test_%.c,build/$(MODE)/test_%,$(wildcard tests/test_*.c))

all: $(TESTS)

build/$(MODE):
	mkdir -p build/$(MODE)

build/$(MODE)/%.o: src/%.c | build/$(MODE)
	$(CC) $(CFLAGS) -c $< -o $@

build/$(MODE)/test_%: tests/test_%.c $(OBJS) | build/$(MODE)
	$(CC) $(CFLAGS) $< $(OBJS) $(LDFLAGS) -lpthread -o $@

run: all
	@for t in $(TESTS); do echo "== $$t"; ./$$t; echo "exit=$$?"; done

# ---- dcache 验收：O3 性能基准与供服务端 ctypes 调用的共享库 ----
O3FLAGS := -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -O3 -march=x86-64-v3 -fPIC -Iinclude
O3DIR   := build/o3

$(O3DIR):
	mkdir -p $(O3DIR)

$(O3DIR)/dcache.o: src/dcache.c include/dcache.h | $(O3DIR)
	$(CC) $(O3FLAGS) -c $< -o $@

$(O3DIR)/dpath.o: src/dpath.c include/dpath.h include/dcache.h | $(O3DIR)
	$(CC) $(O3FLAGS) -c $< -o $@

build/libdcache.so: $(O3DIR)/dcache.o $(O3DIR)/dpath.o
	$(CC) -shared -o $@ $^

lib: build/libdcache.so

build/bench_dcache: tests/bench_dcache.c $(O3DIR)/dcache.o $(O3DIR)/dpath.o | $(O3DIR)
	$(CC) $(O3FLAGS) $< $(O3DIR)/dcache.o $(O3DIR)/dpath.o -o $@ -lpthread

bench: build/bench_dcache
	@./build/bench_dcache

# 一键全量验收（C 正确性 + 性能 + 数据库/API/前端端到端）
verify: lib build/bench_dcache
	bash scripts/verify.sh

clean:
	rm -rf build

-include $(wildcard build/*/*.d)

.PHONY: all run clean lib bench verify
