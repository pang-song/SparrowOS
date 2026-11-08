CXX = g++
CXXFLAGS = -DTEST_MODE -g -O2 -pthread -I../../include -I/usr/include/efi
LDFLAGS = -lpthread

# 最小依赖：被测 TU 与 kernel.elf 是同一份（kpoolmemmgr_HCBv2.cpp）。
# 曾经这里写的是 kpoolmemmgr_HCBv3.cpp —— 文件改名后本 Makefile 就编不过了，
# 套件从那时起一直是"树里有、跑不了"的状态（2026-11-08 修）。
SRCS = test_main.cpp \
       ../../memory/kpoolmemmgr_HCBv2.cpp \
       ../../os_error_definitions.cpp \
       ../panic_stub.cpp

test_kpoolmemmgr: $(SRCS)
	$(CXX) $(CXXFLAGS) -ffunction-sections -fdata-sections \
	    -o $@ $(SRCS) $(LDFLAGS) -Wl,--gc-sections

run: test_kpoolmemmgr
	./test_kpoolmemmgr

clean:
	rm -f test_kpoolmemmgr

.PHONY: run clean
