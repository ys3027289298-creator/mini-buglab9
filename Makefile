CC ?= gcc
PYTHON ?= python3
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

# ---------------------------------------------------------------------------
# 事务冲突修复（txnconflict）专项交付
# ---------------------------------------------------------------------------

# 供 Python 服务端 ctypes 加载的共享库：纯 -O2、不带 sanitizer，
# 避免 ASan 运行时与宿主 Python 冲突；与 C 验收共用 src/txnengine.c。
LIBTXN := build/libtxnengine.so
$(LIBTXN): src/txnengine.c include/txnengine.h
	mkdir -p build
	$(CC) -shared -fPIC -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -Iinclude \
	    -o $@ src/txnengine.c

libtxn: $(LIBTXN)

# 单次判定 ≤100ns 延迟基准（-O2 独立构建，带退出码门限）。
build/opt/bench_txnconflict: tests/bench_txnconflict.c src/txnengine.c \
		include/txnengine.h | build/opt
	$(CC) -O2 -std=c11 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude \
	    -o $@ tests/bench_txnconflict.c src/txnengine.c

bench: build/opt/bench_txnconflict
	./build/opt/bench_txnconflict

# 全量密档扫描：N=1..10000 每档前四条、K=1..20000 每档前三条。
build/opt/txn_tiers: tests/txn_tiers.c tests/txn_tier_lib.h \
		src/txnengine.c include/txnengine.h | build/opt
	$(CC) -O2 -std=c11 -Wall -Wextra -D_POSIX_C_SOURCE=200809L -Iinclude \
	    -o $@ tests/txn_tiers.c src/txnengine.c

tiers: build/opt/txn_tiers
	./build/opt/txn_tiers

build/opt:
	mkdir -p build/opt

# 修复相关 C 验收：题面种子用例（test_txnconflict 是带 main 的演示）
# 与新的硬性验收套件（R1-R4 / 一万事务对账 / 稀疏档位）。
check-txn: build/$(MODE)/test_txnconflict build/$(MODE)/test_txn_accept
	./build/$(MODE)/test_txnconflict
	./build/$(MODE)/test_txn_accept

# Python 端到端集成：ctypes C 核心 + SQLite 事务/冲突表 + 对象存储 + HTTP API。
integration: libtxn
	PYTHONPATH=. $(PYTHON) -m unittest discover -s tests_py -p 'test_*.py' -v

# 一键全量验收（C 门禁 + 密档 + 100ns 基准 + Python 集成 + 现场演示）。
verify: check-txn tiers bench integration
	$(PYTHON) scripts/demo.py

# 启动事务冲突服务与前端仪表盘（http://127.0.0.1:8080）。
serve: libtxn
	PYTHONPATH=. $(PYTHON) -m server.app --host 127.0.0.1 --port 8080

-include $(wildcard build/*/*.d)

.PHONY: all run clean libtxn bench tiers check-txn integration verify serve
