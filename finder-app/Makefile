CROSS_COMPILE ?=
CC = $(CROSS_COMPILE)gcc

all:
	$(CC) $(CFLAGS) $(LDFLAGS) -Wall -o writer writer.c

.PHONY: clean
clean:
	rm -rf *.o writer
