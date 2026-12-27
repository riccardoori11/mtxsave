# mtxsave

Per-project tmux workspaces that survive reboots.


https://github.com/user-attachments/assets/857300fc-6e1e-4b83-aa06-57fe9f3d28c9



Every project gets its own tmux server and its own snapshot. `mtxsave open NAME`
reconnects to the project if it's running, restores its last snapshot if it
isn't, or builds it from its configuration the first time. Detaching saves it.

## Install

Needs Linux, `tmux`, and `bash`. tmux-resurrect is bundled.

```sh
curl -fsSL https://github.com/riccardoori11/mtxsave/releases/latest/download/mtxsave-linux-$(uname -m).tar.gz | tar -xz -C ~/.local
```

This installs to `~/.local` (make sure `~/.local/bin` is on your `PATH`). Run it
again to upgrade. The binaries need glibc 2.34+ (Ubuntu 22.04, Debian 12,
Fedora 35, or newer).

From source, with a C++20 compiler:

```sh
git clone https://github.com/riccardoori11/mtxsave.git && cd mtxsave
make -j && make install     # or PREFIX=/usr/local; CMake also works
```

## Quick start

```sh
cd ~/code/myapp
mtxsave init myapp                  # the current directory becomes the root
$EDITOR "$(mtxsave config myapp)"   # describe windows and panes
mtxsave open myapp
```

Detach with `prefix d` and the project is saved. `mtxsave open myapp`, or just
`mtxsave` for the most recent project, brings it back, even after a reboot.

## Switching projects

<a href="docs/switching.mp4"><img src="docs/switching.gif" alt="Demo: switching from one project to another with the project menu, creating a third, and going back to the first, where the server is still running" width="800"></a>

Inside a project, press `prefix C-p` for a menu of your other projects, or run
`mtxsave open NAME`. Your terminal moves to that project, and the one you leave
is saved and keeps running.

**Create project** at the bottom of the menu asks for a directory and a name,
then moves you to the new project.

To use another key, add this to `~/.config/mtxsave/tmux.conf`:

```tmux
bind g run-shell -b 'mtxsave menu 2>&1'
```

mtxsave leaves `prefix C-p` alone if you bind it yourself. The menu needs tmux
3.0 or newer, and creating a project from it needs 3.2.

## Alerts

When a program rings the terminal bell in a project you aren't looking at, your
status line shows `● NAME`, and the project moves to the top of the
`prefix C-p` menu. Opening it takes you to the window that rang, and the alert
goes away once you've visited that window.

To be told when a long command ends, ring the bell after it:

```sh
make test; printf '\a'
```

For Claude Code, set `"preferredNotifChannel": "terminal_bell"` in
`~/.claude/settings.json`, and it rings when it finishes or needs an answer.

Alerts need tmux 3.0. They go at the start of `status-right`; to place them
yourself, put `#{@mtxsave_alerts}` there in `~/.config/mtxsave/tmux.conf`. To turn
them off, add `set -g bell-action none` to that file.

## Commands

| Command | Description |
| --- | --- |
| `mtxsave open [NAME] [--fresh] [--no-attach]` | Reconnect, restore, or create, then attach |
| `mtxsave` | Open the most recent project |
| `mtxsave menu` | Pick a project to switch to, from inside one |
| `mtxsave new` | Create a project step by step, then open it |
| `mtxsave init NAME [--root DIR]` | Create a project |
| `mtxsave save [NAME \| --all] [--quiet]` | Save a project, or every running one |
| `mtxsave kill [NAME]` | Stop a project without saving |
| `mtxsave rename OLD NEW` | Rename a stopped project |
| `mtxsave delete NAME` | Delete a stopped project and its snapshots |
| `mtxsave list` | Show each project as `running`, `saved`, or `configured` |
| `mtxsave config NAME` | Print the path of a project's configuration |

`--fresh` builds from the configuration instead of the snapshot. `--no-attach`
starts the project in the background. Without `NAME`, commands use the
project you're in, or else the most recent one.

## Configuration

Each project is a file in `~/.config/mtxsave/projects/NAME.conf`:

```ini
# Required. Every pane starts here.
root = ~/code/myapp
# Restore Vim/Neovim from Session.vim (default: true).
editor_sessions = true
# Extra programs to restart on restore.
resurrect_processes = htop

[window code]
# Each pane line is one pane.
pane = nvim

[window server]
# main-vertical (default), main-horizontal, even-vertical, even-horizontal, tiled
layout = even-horizontal
pane = npm run dev
pane = npm test -- --watch

[window shell]
# Blank: just a shell.
pane =
```

Values are literal, so don't quote them, and comments go on their own lines.
A configuration is only used to create a workspace: after changing it, run
`mtxsave open --fresh` to rebuild. Shared tmux settings, such as key bindings,
go in `~/.config/mtxsave/tmux.conf`.

## Saving

Projects are saved when you detach, press `prefix C-s`, or run `mtxsave save`.
Each save is checked, and a failed one keeps the previous snapshot.

To also save every five minutes and at logout, enable the bundled systemd units:

```sh
mkdir -p ~/.config/systemd/user
cp ~/.local/share/mtxsave/systemd/* ~/.config/systemd/user/   # or contrib/systemd/*
systemctl --user daemon-reload
systemctl --user enable --now mtxsave-autosave.timer mtxsave-save-on-shutdown.service
```

## Shell completion

Bash, zsh, and fish completion are installed with mtxsave. For zsh with the
`~/.local` install, add this to `~/.zshrc` before `compinit`:

```sh
fpath=(~/.local/share/zsh/site-functions $fpath)
```

## Files and environment

| | |
| --- | --- |
| `~/.config/mtxsave/` | Projects and the shared `tmux.conf` (`MTXSAVE_CONFIG_HOME` overrides) |
| `~/.local/state/mtxsave/` | Snapshots (`MTXSAVE_STATE_HOME` overrides; no whitespace) |
| `MTXSAVE_RESURRECT_DIR` | Use your own tmux-resurrect checkout instead of the bundled one |

Upgrading from 0.2 or earlier, when the tool was called `work`, moves your
projects automatically the first time you run mtxsave.

## License

[MIT](LICENSE). Bundled tmux-resurrect: [MIT](third_party/tmux-resurrect/LICENSE.md).
