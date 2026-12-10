all:

zephyr: zephyr.c zephyr_png.c zephyr_main.c zephyr.h
	$(CC) -O2 -std=c11 -Wall -Wextra -o $@ zephyr.c zephyr_png.c zephyr_main.c -lm

test: zephyr
	./zephyr test

clean:
	rm -f zephyr

.PHONY: all test clean
