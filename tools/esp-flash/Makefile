CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra
esp-flash: esp-flash.c
	$(CC) $(CFLAGS) -static -o $@ $<
	@file $@ 2>/dev/null | cut -c1-110 || true
clean:
	rm -f esp-flash
test: esp-flash
	python3 -I test_fake_rom.py
.PHONY: clean test
