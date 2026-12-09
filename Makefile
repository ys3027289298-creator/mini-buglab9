CC ?= gcc
# -O2：20ns 级计时门限必须在优化构建下测量（-O0 会给热函数插上大量
# 额外指令）；ASan/UBSan 仍由 MODE 附加，正确性检查不受影响。
BASE ?= -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -Iinclude -g -O2 -MMD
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

build:
	mkdir -p build

build/$(MODE)/%.o: src/%.c | build/$(MODE)
	$(CC) $(CFLAGS) -c $< -o $@

build/$(MODE)/test_%: tests/test_%.c $(OBJS) | build/$(MODE)
	$(CC) $(CFLAGS) $< $(OBJS) $(LDFLAGS) -lpthread -o $@

run: all
	@for t in $(TESTS); do echo "== $$t"; ./$$t; echo "exit=$$?"; done

clean:
	rm -rf build

# ---------------------------------------------------------------------
# writeamp 交付：服务端 FFI 共用的优化共享库、单组件测试、一键验收、
# 本地服务（Python 标准库 + sqlite3 + 本地对象存储，无外部依赖）。
# ---------------------------------------------------------------------
WA_LIB := build/libwriteamp.so

wa-lib: $(WA_LIB)

# 生产/服务端使用的计数与块帧实现，-O2 -fPIC；Python wa_core.py 经 ctypes 调用。
$(WA_LIB): include/writeamp.h src/writeamp.c | build
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -Iinclude -O2 -fPIC \
		-shared src/writeamp.c -o $@

# 只构建并运行 writeamp 验收测试（默认 ASan+UBSan）。
test-writeamp: build/asan/test_writeamp
	./build/asan/test_writeamp

# 20ns 计时基准与万次落盘探针（-O2，独立于 Makefile 的 -g 测试构建）。
build/accept/bench_record: acceptance/bench_record.c src/writeamp.c | build
	mkdir -p build/accept
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -Iinclude -O2 \
		$< src/writeamp.c -o $@

build/accept/disk_probe: acceptance/disk_probe.c src/writeamp.c | build
	mkdir -p build/accept
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -Iinclude -O2 \
		$< src/writeamp.c -o $@

bench-writeamp: build/accept/bench_record
	./build/accept/bench_record

disk-writeamp: build/accept/disk_probe
	mkdir -p build/accept/disk
	./build/accept/disk_probe build/accept/disk/wa10k.bin 512 10000 512

# 一键完整验收：C 双构建测试 + 20ns 基准 + 万次盘测 + 服务端/DB/API/对象存储 E2E。
acceptance:
	bash acceptance/run_acceptance.sh

# 启动写放大服务（先建共享库），默认 127.0.0.1:18080，运行态落在 server/runtime。
serve: $(WA_LIB)
	python3 server/wa_server.py --host 127.0.0.1 --port 18080 --home server/runtime

-include $(wildcard build/*/*.d)

.PHONY: all run clean test-writeamp wa-lib bench-writeamp disk-writeamp acceptance serve
