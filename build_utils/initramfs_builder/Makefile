CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Werror
TARGET   := initramfs-builder-v2
SRCS     := main.cpp builder.cpp
HDRS     := builder.hpp initramfs_v2_format.hpp

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS)
	$(CXX) $(CXXFLAGS) -I. $(SRCS) -o $@

test: $(TARGET)
	python3 tests/test_builder_v2.py ./$(TARGET)

clean:
	rm -f $(TARGET)
