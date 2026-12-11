all:

zephyr: zephyr.c zephyr_png.c zephyr_main.c zephyr.h
	$(CC) -O2 -std=c11 -Wall -Wextra -DZY_BUILD="\"$(shell git -C .. rev-parse --short HEAD 2>/dev/null || echo nogit)\"" -o $@ zephyr.c zephyr_png.c zephyr_main.c -lm

test: zephyr
	./zephyr test

clean:
	rm -f zephyr

asan:
	$(CC) -g -O1 -std=c11 -Wall -Wextra -fsanitize=address,undefined -o /tmp/zephyr_asan zephyr.c zephyr_png.c zephyr_main.c -lm && ASAN_OPTIONS=detect_leaks=0 /tmp/zephyr_asan test

.PHONY: all test clean asan
