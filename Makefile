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

clean:
	rm -rf build run-data
	find . -type d -name __pycache__ -prune -exec rm -rf {} +

# ---- 碎片段统计修复：专项验收 ----
# 供 Python 服务端（ctypes）加载的共享库，纯 -O2、不带 sanitizer，
# 避免 ASan 运行时与宿主 Python 冲突。
LIBFRAG := build/libfrag.so
$(LIBFRAG): src/frag.c src/trim.c include/frag.h include/trim.h
	mkdir -p build
	$(CC) -shared -fPIC -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -Iinclude \
	    -o $@ src/frag.c src/trim.c

libfrag: $(LIBFRAG)

# 严格 50ns 统计延迟门限（-O2 独立基准）。
build/bench_frag: tests/bench_frag.c src/frag.c src/trim.c include/frag.h include/trim.h
	mkdir -p build
	$(CC) -O2 -std=c11 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude \
	    -o $@ tests/bench_frag.c src/frag.c src/trim.c

bench: build/bench_frag
	./build/bench_frag

# 修复相关的两个 C 测试（trim 回归 + frag 八条验收）。
check-frag: build/$(MODE)/test_trim build/$(MODE)/test_frag
	./build/$(MODE)/test_trim
	./build/$(MODE)/test_frag

# Python 端到端集成测试（服务端写入路径 + SQLite 回收表 + HTTP API + 前端 + 对象存储）。
integration: libfrag
	python3 -m unittest discover -s tests_py -p 'test_*.py' -v

# 一键全量验收：C 验收套件 + 50ns 基准 + Python 集成。
acceptance: check-frag bench integration
	@echo "ACCEPTANCE ALL GREEN"

# 启动碎片回收服务端与前端仪表盘（http://127.0.0.1:8080）。
serve: libfrag
	python3 -m server.app --host 127.0.0.1 --port 8080

-include $(wildcard build/*/*.d)

.PHONY: all run clean libfrag bench check-frag integration acceptance serve
