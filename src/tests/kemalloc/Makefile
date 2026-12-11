# kemalloc 宿主验证入口（Phase 0 + Phase 1）
#
#   make run                 单线程正确性 + 随机扰动 + 不变量巡检
#   make asan                ASan + UBSan 同一套测试
#   make compile-kernel-flags 核心 TU 用内核 flags 只编译（不链接）
#
# 核心 TU 与内核共用；宿主差异只在 host_port.cpp。

CXX      ?= g++
ROOT     := ../..
INC      := $(ROOT)/include
CORE_DIR := $(ROOT)/memory/kemalloc
CORE     := sc slab kemalloc
CORE_SRC := $(addprefix $(CORE_DIR)/,$(addsuffix .cpp,$(CORE)))

HOST_FLAGS := -std=c++23 -pthread -g -O2 -I$(INC) \
              -Wall -Wextra -Wno-unused-parameter -Werror=class-memaccess \
              -DKEMALLOC_HOST_PORT

KERNEL_FLAGS := -std=c++23 -O2 -I$(INC) -Werror=class-memaccess \
                -nostdlib -ffreestanding \
                -fno-use-cxa-atexit -fno-exceptions -fno-threadsafe-statics \
                -fno-rtti -fno-PIC -mgeneral-regs-only -mno-red-zone \
                -fno-stack-protector -DKERNEL_MODE

.PHONY: run asan compile-kernel-flags clean

run: test.x
	./test.x

test.x: test_main.cpp host_port.cpp $(CORE_SRC)
	$(CXX) $(HOST_FLAGS) -o $@ $^

asan: test_asan.x
	./test_asan.x

test_asan.x: test_main.cpp host_port.cpp $(CORE_SRC)
	$(CXX) $(HOST_FLAGS) -O1 -fsanitize=address,undefined \
	    -fno-omit-frame-pointer -o $@ $^

compile-kernel-flags:
	@mkdir -p build-kflags
	@for f in $(CORE_SRC); do \
	    echo "  [kernel-flags] $$f"; \
	    $(CXX) $(KERNEL_FLAGS) -c $$f -o build-kflags/$$(basename $$f .cpp).o || exit 1; \
	done
	@echo "kernel-flags compile OK"

clean:
	rm -f test.x test_asan.x
	rm -rf build-kflags
