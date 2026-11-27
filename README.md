# mtxsave

Per-project tmux workspaces that survive reboots.

`mtxsave` gives every project its own tmux server and its own saved snapshot.
`mtxsave open NAME` does whichever of these applies:

1. **Reconnect** if the project's server is still running.
2. **Restore** the last snapshot (windows, panes, working directories, and
   optionally Vim/Neovim sessions) if the server is gone.
3. **Create** the windows and panes from the project's configuration if
   there is no snapshot yet.

Detaching saves the project automatically, so closing the terminal or
rebooting loses nothing. Each project runs on a separate tmux server, which
means one project's snapshot never contains another project's sessions, and
killing one project leaves the others alone.

`mtxsave` is a small C++20 program built on
[tmuxinator](https://github.com/tmuxinator/tmuxinator), which creates the
layouts, and [tmux-resurrect](https://github.com/tmux-plugins/tmux-resurrect),
which saves and restores them.

## Requirements

- Linux
- A C++20 compiler (GCC 11+ or Clang 14+) with Make, or CMake 3.20+
- At runtime: `tmux`, `tmuxinator`, `bash`, and a tmux-resurrect checkout

Install the runtime dependencies. For example:

```sh
# Fedora
sudo dnf install tmux rubygem-tmuxinator
# Debian / Ubuntu
sudo apt install tmux tmuxinator

git clone https://github.com/tmux-plugins/tmux-resurrect ~/.tmux/plugins/tmux-resurrect
```

`mtxsave` finds tmux-resurrect in `$XDG_CONFIG_HOME/tmux/plugins/tmux-resurrect`,
`~/.tmux/plugins/tmux-resurrect`, or `~/.config/tmux/plugins/tmux-resurrect`.
For any other location, set `MTXSAVE_RESURRECT_DIR`. You don't need to load the
plugin in your own `tmux.conf`; `mtxsave` loads it into each project server.

## Installation

### Prebuilt binary

Download the latest release for your machine (x86_64 or aarch64) and unpack it
into `~/.local`:

```sh
curl -fsSL https://github.com/riccardoori11/mtxsave/releases/latest/download/mtxsave-linux-$(uname -m).tar.gz | tar -xz -C ~/.local
```

This installs `~/.local/bin/mtxsave`, shell completion for bash, zsh, and fish,
and the optional systemd units in `~/.local/share/mtxsave/systemd/`. Make sure
`~/.local/bin` is on your `PATH`. For a system-wide install, unpack into
`/usr/local` with `sudo tar -xz -C /usr/local` instead. To upgrade, run the
same command again.

The binaries need glibc 2.34 or newer (Ubuntu 22.04, Debian 12, Fedora 35,
RHEL 9, and later). Each release lists their checksums in `SHA256SUMS`.

### From source

```sh
git clone https://github.com/riccardoori11/mtxsave.git
cd mtxsave
make -j
make install            # installs to ~/.local by default
```

`make install` installs `~/.local/bin/mtxsave` and completion for bash, zsh, and fish.
Use `make install PREFIX=/usr/local` (with `sudo`) for a system-wide install.

With CMake instead:

```sh
cmake -S . -B build-cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build-cmake
cmake --install build-cmake --prefix ~/.local
```

### Upgrading from 0.2 or earlier

Up to 0.2, files lived in `~/.config/work` and `~/.local/state/work`,
project files were named `NAME.work`, and the variables were called
`WORK_CONFIG_HOME`, `WORK_STATE_HOME`, and `WORK_RESURRECT_DIR`. The first time
you run 0.3 or newer, it moves your projects and snapshots to the new
locations and renames the project files to `NAME.conf`.

Projects that are still running under the old version must be stopped first.
`mtxsave` lists any it finds. Detach from each one, which saves it, and stop
it with `tmux -L work-NAME kill-server`. If you set the `WORK_*` variables,
rename them to `MTXSAVE_*` and move those folders yourself.

## Quick start

```sh
cd ~/code/myapp
mtxsave init myapp            # uses the current directory as the project root
$EDITOR "$(mtxsave config myapp)"
mtxsave open myapp
```

Work as usual, then detach with `prefix d`. The project is saved. Later, even
after a reboot:

```sh
mtxsave open myapp            # restores the saved workspace
mtxsave                       # or just this: reopens the most recent project
```

## Commands

| Command | Description |
| --- | --- |
| `mtxsave` | Open the most recent project |
| `mtxsave init NAME [--root DIR]` | Create a project configuration (root defaults to the current directory) |
| `mtxsave open [NAME] [--no-attach] [--fresh]` | Reconnect, restore, or create, then attach |
| `mtxsave save [NAME] [--quiet]` | Save a running project |
| `mtxsave save --all [--quiet]` | Save every running project |
| `mtxsave kill [NAME]` | Stop a project's server without saving |
| `mtxsave rename OLD NEW` | Rename a project, keeping its snapshots. Stop the project first. |
| `mtxsave delete NAME` | Delete a project and its snapshots. Stop the project first. This can't be undone. |
| `mtxsave list` | List projects and whether each is `running`, `saved`, or `configured` |
| `mtxsave config NAME` | Print the path of the project's configuration file |

`--fresh` ignores the snapshot and builds the workspace from the configuration
(it has no effect when the project is already running). `--no-attach` starts
or restores the project in the background.

When `NAME` is omitted inside a project, `mtxsave` uses that project, so
`mtxsave save` or `prefix C-s` inside tmux saves the current workspace. Outside
tmux it uses the most recently opened project.

Project names are 1–48 letters, digits, underscores or hyphens, and must
start with a letter or digit. Open projects from a regular terminal, not from
inside another tmux session.

## Project configuration

Each project is a plain-text file in `~/.config/mtxsave/projects/NAME.conf`:

```ini
# Values are literal; do not add quotes.
root = ~/code/myapp
editor_sessions = true
resurrect_processes = htop tail

[window code]
pane = nvim

[window server]
layout = even-horizontal
pane = npm run dev
pane = npm test -- --watch

[window shell]
pane =
```

Global settings (before the first window):

| Setting | Description |
| --- | --- |
| `root` | **Required.** Absolute path, or one starting with `~/`. All panes start here. |
| `editor_sessions` | `true` (default) or `false`. When `true`, Vim and Neovim are restored from their session files (`Session.vim`, for example via [vim-obsession](https://github.com/tpope/vim-obsession)). |
| `resurrect_processes` | Extra programs to restart on restore, in tmux-resurrect's [`@resurrect-processes` syntax](https://github.com/tmux-plugins/tmux-resurrect/blob/master/docs/restoring_programs.md). |

Window settings (after `[window NAME]`):

| Setting | Description |
| --- | --- |
| `pane` | **At least one required.** The command to run in a pane; leave it blank for a shell. Each extra `pane` line splits the window. |
| `layout` | `main-vertical` (default), `main-horizontal`, `even-vertical`, `even-horizontal`, or `tiled`. |

The configuration is only used to **create** a workspace. Once a project has a
snapshot, `mtxsave open` restores the snapshot instead. Use `mtxsave open --fresh`
after you change the configuration.

Settings for every project's tmux server, such as key bindings or a status
bar, go in `~/.config/mtxsave/tmux.conf`.

## Saving

A project is saved:

- whenever a client detaches,
- when you press `prefix C-s` inside the project,
- when you run `mtxsave save`.

A save is checked before it's accepted. If tmux-resurrect fails or writes an
incomplete snapshot, the previous snapshot is kept.

### Autosave with systemd (optional)

mtxsave comes with user units that save every running project every five
minutes and when your session ends. They're in `contrib/systemd/` in the
source, or `~/.local/share/mtxsave/systemd/` with the prebuilt binary. Copy
them from there:

```sh
mkdir -p ~/.config/systemd/user
cp contrib/systemd/* ~/.config/systemd/user/     # or ~/.local/share/mtxsave/systemd/*
systemctl --user daemon-reload
systemctl --user enable --now mtxsave-autosave.timer mtxsave-save-on-shutdown.service
```

The units expect `mtxsave` in `~/.local/bin`. Edit `ExecStart`/`ExecStop` if you
installed it somewhere else.

## Shell completion

Completion for commands, options, and project names is available for bash,
zsh, and fish. `make install` (and `cmake --install`) installs all three.

- **bash:** works after installing, given the `bash-completion` package. To
  use it without installing, add this to `~/.bashrc`:

  ```sh
  source /path/to/mtxsave/completions/bash/mtxsave
  ```

- **zsh:** a system-wide install (`PREFIX=/usr/local`) works as is. With the
  default `~/.local` prefix, add the directory to `fpath` in `~/.zshrc`,
  before `compinit` runs (or before your framework, such as Oh My Zsh, loads):

  ```sh
  fpath=(~/.local/share/zsh/site-functions $fpath)
  autoload -U compinit && compinit
  ```

  Run `rm -f ~/.zcompdump*` if the completion doesn't appear in a new shell.

- **fish:** works after installing with either prefix. To use it without
  installing, copy `completions/fish/mtxsave.fish` to
  `~/.config/fish/completions/`.

## Files and environment

| Path | Contents |
| --- | --- |
| `~/.config/mtxsave/projects/*.conf` | Project configurations |
| `~/.config/mtxsave/tmux.conf` | Optional shared tmux settings |
| `~/.local/state/mtxsave/projects/NAME/` | Snapshots and generated tmux/tmuxinator files |

| Variable | Effect |
| --- | --- |
| `MTXSAVE_CONFIG_HOME` | Overrides the configuration directory (default `$XDG_CONFIG_HOME/mtxsave`) |
| `MTXSAVE_STATE_HOME` | Overrides the state directory (default `$XDG_STATE_HOME/mtxsave`). Must not contain whitespace, which tmux-resurrect doesn't support. |
| `MTXSAVE_RESURRECT_DIR` | Location of the tmux-resurrect checkout |

## Development

There is no test suite at the moment. The former Python integration and smoke
tests are in git history at commit `1e2336f`. Architecture diagrams are in
`docs/architecture/`.

## License

[MIT](LICENSE)
