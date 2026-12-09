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

# 碎片整理引擎：供 Python 服务端 ctypes 加载的共享库（release 优化）。
LIB := build/libmemcompact.so
# 80ns 申请延迟基准（独立 release 构建，不带 sanitizer）。
BENCH := build/release/bench_mc_alloc

all: $(TESTS)

build/$(MODE):
	mkdir -p build/$(MODE)

build/$(MODE)/%.o: src/%.c | build/$(MODE)
	$(CC) $(CFLAGS) -c $< -o $@

build/$(MODE)/test_%: tests/test_%.c $(OBJS) | build/$(MODE)
	$(CC) $(CFLAGS) $< $(OBJS) $(LDFLAGS) -lpthread -o $@

lib: $(LIB)

$(LIB): src/mc_arena.c include/mc_arena.h
	mkdir -p build
	$(CC) -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -fPIC -Iinclude -shared src/mc_arena.c -o $@

bench: $(BENCH)

$(BENCH): tools/bench_mc_alloc.c src/mc_arena.c include/mc_arena.h
	mkdir -p build/release
	$(CC) -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Iinclude tools/bench_mc_alloc.c src/mc_arena.c -o $@

# release 验收二进制（verify.py 编排用；速度快，数值为正式证据）。
RELFLAGS := -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Iinclude -Itests
REL_TESTS := build/release/test_memcompact build/release/test_mc_accept \
              build/release/test_mc_scale build/release/test_mc_stress
release-tests: $(REL_TESTS) $(BENCH)

build/release/test_memcompact: tests/test_memcompact.c src/memcompact.c
	mkdir -p build/release
	$(CC) $(RELFLAGS) tests/test_memcompact.c src/memcompact.c -o $@

build/release/test_mc_accept: tests/test_mc_accept.c src/mc_arena.c
	mkdir -p build/release
	$(CC) $(RELFLAGS) tests/test_mc_accept.c src/mc_arena.c -o $@

build/release/test_mc_scale: tests/test_mc_scale.c src/mc_arena.c
	mkdir -p build/release
	$(CC) $(RELFLAGS) tests/test_mc_scale.c src/mc_arena.c -o $@

build/release/test_mc_stress: tests/test_mc_stress.c src/mc_arena.c
	mkdir -p build/release
	$(CC) $(RELFLAGS) tests/test_mc_stress.c src/mc_arena.c -o $@

run-release: release-tests
	./build/release/test_memcompact
	./build/release/test_mc_accept
	./build/release/test_mc_scale
	./build/release/test_mc_stress
	./build/release/bench_mc_alloc

run: all
	@for t in $(TESTS); do echo "== $$t"; ./$$t; echo "exit=$$?"; done

serve: lib
	python3 server/mc_server.py

verify:
	python3 tools/verify.py

clean:
	rm -rf build

-include $(wildcard build/*/*.d)

.PHONY: all run clean lib bench serve verify release-tests run-release
