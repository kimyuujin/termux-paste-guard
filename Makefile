CC ?= cc
CFLAGS ?= -O2 -std=c11 -Wall -Wextra -Werror
TARGET := termux-paste-guard

.PHONY: all build test install uninstall clean

all: build

build: $(TARGET)

$(TARGET): src/termux_paste_guard.c
	$(CC) $(CFLAGS) -o $@ $<

test: $(TARGET)
	python3 tests/test_paste_guard.py

install:
	sh scripts/install.sh

uninstall:
	sh scripts/install.sh --uninstall

clean:
	rm -f $(TARGET)
