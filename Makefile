CC=gcc
CFLAGS=-Wall -Wextra -O2 $(shell pkg-config --cflags gtk+-3.0 libpulse-simple)
LDLIBS=$(shell pkg-config --libs gtk+-3.0 libpulse-simple) -lm -lpthread

TARGET=guitarra
SRC=main.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
