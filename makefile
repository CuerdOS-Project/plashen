
CC = gcc
CFLAGS = -Wall -Wextra -O2
LDLIBS = -lm $(shell pkg-config --libs libwebpdemux)

TARGET = plashen

all:
	$(CC) $(CFLAGS) src/main.c -o $(TARGET) $(LDLIBS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
