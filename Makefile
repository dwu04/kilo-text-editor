CC = cc
CFLAGS = -Wall -Wextra -Wpedantic

.PHONY: run clean

kilo: kilo.c
	$(CC) $(CFLAGS) $< -o $@

run: kilo
	./kilo

clean:
	rm -f kilo
