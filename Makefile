.DEFAULT_GOAL := all
CC := ick
CFLAGS := -std=c17 -O2 -g -Wall -Wextra -Werror
CPPFLAGS += $(shell pkg-config --cflags libcurl openssl)
LDLIBS += $(shell pkg-config --libs libcurl openssl)

.PHONY: all check clean
all: this_now

this_now: this_now.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

check: this_now
	$(NODE) --test test/sms.test.mjs

clean:
	rm -f this_now

NODE := node
