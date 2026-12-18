# kemalloc 宿主验证入口（Phase 0/1/2/3）
#
#   make run                 默认 4096 + 8192 两档 SMALL_MAX
#   make asan                ASan + UBSan 同一套测试
#   make tsan                TSan 并发冒烟（自定义原子用 GCC 内建）
#   make compile-kernel-flags 核心 TU 用内核 flags 只编译（不链接）

CXX      ?= g++
ROOT     := ../../..
INC      := $(ROOT)/src/include
CORE_DIR := $(ROOT)/src/memory/kemalloc
CORE     := sc slab meta_pool pagemap bins extent cache sweeper kemalloc
CORE_SRC := $(addprefix $(CORE_DIR)/,$(addsuffix .cpp,$(CORE)))

HOST_FLAGS := -std=c++23 -pthread -g -O2 -I$(INC) \
              -Wall -Wextra -Wno-unused-parameter -Werror=class-memaccess \
              -DKEMALLOC_HOST_PORT

KERNEL_FLAGS := -std=c++23 -O2 -I$(INC) -Werror=class-memaccess \
                -nostdlib -ffreestanding \
                -fno-use-cxa-atexit -fno-exceptions -fno-threadsafe-statics \
                -fno-rtti -fno-PIC -mgeneral-regs-only -mno-red-zone \
                -fno-stack-protector -DKERNEL_MODE

.PHONY: run asan tsan compile-kernel-flags m1 m1-full m1-asan m1-tsan clean

run: test.x
	./test.x --small-max=4096
	./test.x --small-max=8192

test.x: test_main.cpp host_port.cpp $(CORE_SRC)
	$(CXX) $(HOST_FLAGS) -o $@ $^

asan: test_asan.x
	./test_asan.x --small-max=4096
	./test_asan.x --small-max=8192

test_asan.x: test_main.cpp host_port.cpp $(CORE_SRC)
	$(CXX) $(HOST_FLAGS) -O1 -fsanitize=address,undefined \
	    -fno-omit-frame-pointer -o $@ $^

tsan: test_tsan.x
	./test_tsan.x --small-max=4096 --quick

test_tsan.x: test_main.cpp host_port.cpp $(CORE_SRC)
	$(CXX) $(HOST_FLAGS) -O1 -fsanitize=thread \
	    -fno-omit-frame-pointer -o $@ $^

M1_SRC := m1_main.cpp host_port.cpp $(CORE_SRC)

m1: m1.x
	./m1.x --threads=8 --ops=50000 --seed=1

m1-full: m1.x
	./m1.x --threads=8 --ops=1000000 --seed=1

m1-asan: m1_asan.x
	./m1_asan.x --threads=8 --ops=50000 --seed=1

m1-tsan: m1_tsan.x
	./m1_tsan.x --threads=4 --ops=50000 --seed=1

m1.x: $(M1_SRC)
	$(CXX) $(HOST_FLAGS) -o $@ $^

m1_asan.x: $(M1_SRC)
	$(CXX) $(HOST_FLAGS) -O1 -fsanitize=address,undefined \
	    -fno-omit-frame-pointer -o $@ $^

m1_tsan.x: $(M1_SRC)
	$(CXX) $(HOST_FLAGS) -O1 -fsanitize=thread \
	    -fno-omit-frame-pointer -o $@ $^

compile-kernel-flags:
	@mkdir -p build-kflags
	@for f in $(CORE_SRC); do \
	    echo "  [kernel-flags] $$f"; \
	    $(CXX) $(KERNEL_FLAGS) -c $$f -o build-kflags/$$(basename $$f .cpp).o || exit 1; \
	done
	@echo "kernel-flags compile OK"

clean:
	rm -f test.x test_asan.x test_tsan.x m1.x m1_asan.x m1_tsan.x
	rm -rf build-kflags
