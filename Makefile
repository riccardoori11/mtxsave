CXX ?= g++
CPPFLAGS += -Iinclude
CXXFLAGS ?= -std=c++20 -O2 -g -Wall -Wextra -Wpedantic -Wconversion -Wshadow
PREFIX ?= $(HOME)/.local
SOURCES := src/main.cpp src/process.cpp src/project.cpp
HEADERS := $(wildcard include/work/*.hpp)

.PHONY: all install clean
all: build/mtxsave

build/mtxsave: $(SOURCES) $(HEADERS)
	mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SOURCES) $(LDFLAGS) -o $@

install: build/mtxsave
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 755 build/mtxsave "$(DESTDIR)$(PREFIX)/bin/mtxsave"
	install -d "$(DESTDIR)$(PREFIX)/share/bash-completion/completions"
	install -m 644 completions/bash/mtxsave "$(DESTDIR)$(PREFIX)/share/bash-completion/completions/mtxsave"

clean:
	rm -rf build
