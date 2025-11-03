.PHONY: all clean

CFLAGS ?= -O2 -std=c11 -Wall -Wextra

all: code

code: main.c buddy.c buddy.h utils.h
	gcc $(CFLAGS) -o code main.c buddy.c

clean:
	rm -f code test