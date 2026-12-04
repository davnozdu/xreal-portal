CC ?= cc
CFLAGS ?= -Os -Wall -Wextra -static
OUT ?= build/xreal-portal

ZIG := zig cc -target aarch64-linux-musl
STRIP := llvm-strip

all: host

host: build
	$(CC) -Os -Wall -Wextra -o build/xreal-portal src/portal.c

dev: build
	$(CC) -O1 -g -Wall -Wextra -fsanitize=address,undefined -o build/xreal-portal-dev src/portal.c

arm64: build
	$(ZIG) -Os -static -Wall -Wextra -o $(OUT) src/portal.c
	$(STRIP) $(OUT) 2>/dev/null || true
	@file $(OUT)
	@ls -l $(OUT)

build:
	@mkdir -p build

clean:
	rm -rf build

.PHONY: all host dev arm64 build clean
