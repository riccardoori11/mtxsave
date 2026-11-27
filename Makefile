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
	install -d "$(DESTDIR)$(PREFIX)/share/zsh/site-functions"
	install -m 644 completions/zsh/_mtxsave "$(DESTDIR)$(PREFIX)/share/zsh/site-functions/_mtxsave"
	install -d "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d"
	install -m 644 completions/fish/mtxsave.fish "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d/mtxsave.fish"

clean:
	rm -rf build
