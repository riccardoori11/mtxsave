CXX ?= g++
CPPFLAGS += -Iinclude
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wshadow
PREFIX ?= $(HOME)/.local
SOURCES := src/main.cpp src/agents.cpp src/codex.cpp src/history.cpp src/picker.cpp src/process.cpp src/project.cpp
OBJECTS := $(SOURCES:src/%.cpp=build/%.o)

.PHONY: all test install clean FORCE
all: build/mtxsave

test: build/mtxsave
	python3 tests/test_suspended.py
	python3 tests/test_recover.py
	python3 tests/test_update.py
	python3 tests/test_codex.py
	python3 tests/test_agents.py
	python3 tests/test_menu.py

build/mtxsave: $(OBJECTS) build/flags/LDFLAGS
	$(CXX) $(CXXFLAGS) $(OBJECTS) $(LDFLAGS) -o $@

build/%.o: src/%.cpp Makefile build/flags/CXX build/flags/CPPFLAGS build/flags/CXXFLAGS
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

-include $(OBJECTS:.o=.d)

# build/flags holds the flags last built with, so that changing one rebuilds.
# A plain `make install` reuses them, unless the Makefile has changed since.
FLAGS := CXX CPPFLAGS CXXFLAGS LDFLAGS
built = $(file <build/flags/$1)
ifeq ($(MAKECMDGOALS)$(shell [ build/mtxsave -nt Makefile ] && echo /built),install/built)
$(foreach flag,$(FLAGS),$(if $(wildcard build/flags/$(flag)),$(eval $(flag) := $$(call built,$(flag)))))
endif
$(foreach flag,$(FLAGS),$(if $(findstring |$($(flag))|,|$(call built,$(flag))|),,$(eval build/flags/$(flag): FORCE)))
build/flags/%:
	@mkdir -p $(@D)
	@printf '%s\n' '$(subst ','\'',$($*))' >$@

install: build/mtxsave
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 755 build/mtxsave "$(DESTDIR)$(PREFIX)/bin/mtxsave"
	install -d "$(DESTDIR)$(PREFIX)/share/bash-completion/completions"
	install -m 644 completions/bash/mtxsave "$(DESTDIR)$(PREFIX)/share/bash-completion/completions/mtxsave"
	install -d "$(DESTDIR)$(PREFIX)/share/zsh/site-functions"
	install -m 644 completions/zsh/_mtxsave "$(DESTDIR)$(PREFIX)/share/zsh/site-functions/_mtxsave"
	install -d "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d"
	install -m 644 completions/fish/mtxsave.fish "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d/mtxsave.fish"
	# Bundled tmux-resurrect; scripts keep their executable bit.
	find third_party/tmux-resurrect -type f | while IFS= read -r file; do \
		if [ -x "$$file" ]; then mode=755; else mode=644; fi; \
		install -D -m "$$mode" "$$file" "$(DESTDIR)$(PREFIX)/share/mtxsave/tmux-resurrect/$${file#third_party/tmux-resurrect/}" || exit 1; \
	done

clean:
	rm -rf build
