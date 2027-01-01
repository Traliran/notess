# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Traliran

CC      ?= gcc
TARGET  := notess
SRC     := main.c cache.c image.c
HEADERS := cache.h image.h
TEST_SRC := tests/test_notess.c
TEST_BIN := tests/test_notess
COV_BIN  := tests/test_notess_cov

CFLAGS   += -O2 -Wall -Wextra -Wpedantic -std=c11
GTKFLAGS := $(shell pkg-config --cflags gtk4 libcurl)
LDLIBS   := $(shell pkg-config --libs gtk4 libcurl) -lpthread

PREFIX   ?= /usr/local
BINDIR   := $(PREFIX)/bin

all: $(TARGET)

$(TARGET): $(SRC) $(HEADERS)
	$(CC) $(CFLAGS) $(GTKFLAGS) -o $@ $(SRC) $(LDLIBS)

test: $(TEST_BIN)
	./$(TEST_BIN)

$(TEST_BIN): $(TEST_SRC) $(SRC) $(HEADERS)
	$(CC) $(CFLAGS) $(GTKFLAGS) -o $@ $(TEST_SRC) cache.c image.c $(LDLIBS)

coverage: $(TEST_SRC) $(SRC) $(HEADERS)
	$(CC) $(CFLAGS) -O0 -g --coverage $(GTKFLAGS) -o $(COV_BIN) $(TEST_SRC) cache.c image.c $(LDLIBS) --coverage
	./$(COV_BIN)
	gcov -b -c tests/test_notess_cov-test_notess.gcno tests/test_notess_cov-cache.gcno tests/test_notess_cov-image.gcno

clean:
	rm -f $(TARGET) $(TEST_BIN) $(COV_BIN) *.gcno *.gcda *.gcov tests/*.gcno tests/*.gcda tests/*.gcov

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)

.PHONY: all test coverage clean install uninstall
