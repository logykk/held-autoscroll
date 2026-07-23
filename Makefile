CC ?= cc
CFLAGS ?= -O2
CFLAGS += -std=c17 -Wall -Wextra -Werror

BIN := held-autoscroll
SRC := src/main.c src/autoscroll.c

.PHONY: all test clean

all: $(BIN)

$(BIN): $(SRC) src/autoscroll.h
	$(CC) $(CFLAGS) -o $@ $(SRC)

test: $(BIN)
	$(CC) $(CFLAGS) -o tests/autoscroll_test tests/autoscroll_test.c src/autoscroll.c
	./tests/autoscroll_test

clean:
	rm -f $(BIN) tests/autoscroll_test
