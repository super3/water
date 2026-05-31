# Host unit tests for the Pebble watchapp's UI/SDK-free core.
# No Pebble SDK required — just a C compiler.
#
#   make test    build and run the tests
#   make clean   remove the built binary

CC      ?= cc
CFLAGS  ?= -std=c11 -Wall -Wextra -Werror -O0 -g
CORE     = ../src/c/water_core.c
HEADER   = ../src/c/water_core.h
TEST     = test_water_core.c
BIN      = run_tests

.PHONY: test clean

test: $(BIN)
	./$(BIN)

$(BIN): $(CORE) $(HEADER) $(TEST)
	$(CC) $(CFLAGS) $(CORE) $(TEST) -o $(BIN)

clean:
	rm -f $(BIN)
