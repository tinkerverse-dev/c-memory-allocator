CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2 -pthread -Iinclude
SAN_CFLAGS ?= -std=c11 -Wall -Wextra -Werror -g -O1 -pthread -fsanitize=address,undefined -fno-omit-frame-pointer -Iinclude

CORE_SRCS = src/allocator.c
BIN_SRCS = $(CORE_SRCS) src/main.c
TEST_SRCS = $(CORE_SRCS) tests/test_main.c

.PHONY: all test sanitize clean

all: build/allocator_demo

build/allocator_demo: $(BIN_SRCS) include/allocator.h
	@mkdir -p build
	$(CC) $(CFLAGS) $(BIN_SRCS) -o build/allocator_demo

test: $(TEST_SRCS) include/allocator.h
	@mkdir -p build
	$(CC) $(CFLAGS) $(TEST_SRCS) -o build/test_allocator
	./build/test_allocator

sanitize: $(TEST_SRCS) include/allocator.h
	@mkdir -p build
	$(CC) $(SAN_CFLAGS) $(TEST_SRCS) -o build/test_allocator_san
	./build/test_allocator_san

clean:
	rm -rf build *.o *.dSYM
