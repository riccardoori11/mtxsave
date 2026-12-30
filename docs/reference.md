# mtxsave reference

- [Commands](#commands)
- [Project configuration](#project-configuration)
- [Project menu](#project-menu)
- [Alerts](#alerts)
- [Saving](#saving)
- [Shell completion](#shell-completion)
- [Files and environment](#files-and-environment)
- [Requirements](#requirements)

## Commands

| Command | Description |
| --- | --- |
| `mtxsave` | Open the most recent project |
| `mtxsave open [NAME] [--fresh] [--no-attach]` | Reconnect if running, else restore the last snapshot, else build from the configuration |
| `mtxsave menu` | Pick a project to switch to, from inside one |
| `mtxsave new` | Create a project step by step, then open it |
| `mtxsave init NAME [--root DIR]` | Create a project in the current directory, or in `DIR` |
| `mtxsave adopt [NAME]` | Create a project from the ordinary tmux session you're in |
| `mtxsave branch BRANCH [PROJECT]` | Open a git branch in a workspace of its own |
| `mtxsave save [NAME \| --all] [--quiet]` | Save a project, or every running one |
| `mtxsave history [NAME] [--all]` | List the earlier saves of a project |
| `mtxsave recover [WINDOW] [--at NUMBER] [--project NAME]` | Recover one saved window in a running project |
| `mtxsave open [NAME] --at NUMBER` | Go back to one of them |
| `mtxsave open -` | Go back to the previous project |
| `mtxsave stop [NAME \| --all]` | Save a project, then stop it; if saving fails, it keeps running |
| `mtxsave kill [NAME]` | Stop a project without saving |
| `mtxsave rename OLD NEW` | Rename a stopped project |
| `mtxsave delete NAME [--worktree]` | Delete a stopped project and its snapshots; `--worktree` also removes the folder of a branch workspace |
| `mtxsave list` | Show each project as `running` (green), `saved` (blue), or `configured`. No colors in a pipe or with `NO_COLOR` |
| `mtxsave config NAME` | Print the path of a project's configuration |

`--fresh` builds from the configuration instead of the snapshot, if the project
isn't running. `--no-attach` starts it in the background. Without `NAME`,
commands use the project you're in, or else the most recent one.

### Adopting a tmux session

Already have a tmux session set up? Run `mtxsave adopt` inside it. The new project
gets the same windows, panes, folders, and text on screen. The session itself
stays as it is, because programs can't move from one tmux server to another:
close your editors there, detach, and run `mtxsave open NAME`.

Editors are reopened. The commands that were running are also written to the
project's configuration, for `mtxsave open NAME --fresh`. Check that file before
sharing it, as commands can contain passwords.

### Branch workspaces

`mtxsave branch fix-login`, inside the project `myapp`, creates the project
`myapp-fix-login` and opens it. It has a [git worktree](https://git-scm.com/docs/git-worktree)
next to the original folder, so both branches stay checked out, each with its own
panes. `mtxsave open myapp@fix-login` does the same from anywhere.

- A branch that doesn't exist yet is created from the current commit of the
  project you're in. An existing local or remote one is checked out.
- The configuration is copied from the original project. Two workspaces that use
  the same port will clash.
- A worktree only has files that are in git. Copy what else you need, such as
  `.env`, or have `on_start` do it.
- `mtxsave delete myapp-fix-login` keeps the files. With `--worktree` it removes
  them too, unless there are changes or untracked files. Files that git ignores
  are removed with it. The branch is always kept.

## Project configuration

Each project is a file in `~/.config/mtxsave/projects/NAME.conf`:

```ini
# Required. Every pane starts here.
root = ~/code/myapp
# Restore Vim/Neovim from Session.vim (default: true).
editor_sessions = true
# Bring back what was on screen (default: true).
terminal_output = true
# Reopen Claude Code conversations (default: true).
claude_sessions = true
# Reopen Codex conversations (default: true).
codex_sessions = true
# Extra programs to restart on restore.
resurrect_processes = htop
# Commands to run in the root when the project starts and when it stops.
on_start = docker compose up -d
on_stop = docker compose down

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
The configuration is only used to create a workspace. To rebuild after changing
it, run `mtxsave stop NAME`, then `mtxsave open NAME --fresh`.

`on_start` runs before the panes are created, whenever the project wasn't running
yet. `on_stop` runs after `mtxsave stop` or `mtxsave kill`, but not when the
computer shuts down. Neither can use mtxsave on the project itself.

Shared tmux settings, such as key bindings, go in `~/.config/mtxsave/tmux.conf`.

## Project menu

`prefix C-p` lists your other projects, with a live preview of the selected one.
Projects that need you come first, then running ones. Running projects are green,
saved ones blue, and those that were never opened gray.

If a project runs Claude Code or Codex, the menu says what it is doing: `working`,
`waiting for you` when it asks something or needs your approval, or `done 5m ago`.
It says just `running` a day later, or if it can't tell. Claude Code notes this in
`~/.claude/sessions`. Codex shows it in its terminal title and `~/.codex/sessions`.

Type to search: `dst` finds `docs-site`. As in Vim, Escape switches to normal mode,
where keys are commands, and `i` switches back to typing.

| While typing | |
| --- | --- |
| Tab | Complete the selected name |
| Enter or a click | Open the selected project |
| Arrows or `C-n` `C-p` | Move |
| `C-u` | Clear the search |
| Escape | Normal mode, keeping the search |

| Normal mode | |
| --- | --- |
| `i` | Type again |
| `j` `k`, arrows, or `C-n` `C-p` | Move |
| `gg` `G`, `C-d` `C-u` | First or last, half a page down or up |
| Enter, `l`, or a click | Open |
| `1` to `9` | Open that project |
| Tab | Complete the selected name |
| `c` | Create a project |
| `q` or Escape | Close (Escape first clears a search) |

`C-c` always closes the menu.

In terminals narrower than about 80 columns there is no preview.

A project whose tmux server is suspended or stuck is shown as "not responding". The
other projects keep working.

To open the menu with another key, add this to `~/.config/mtxsave/tmux.conf`:

```tmux
bind g run-shell -b 'mtxsave menu 2>&1'
```

`prefix L` goes back to the project you switched from, and pressing it again
returns. mtxsave leaves `prefix C-p`, `prefix L`, and `prefix U` alone if you bind them yourself.

## Alerts

When something in another project needs you, your status line shows `● NAME`:

- **Green:** Claude Code or Codex is done, or was within ten seconds before you left.
  Visiting the project clears it.
- **Yellow:** Claude Code or Codex is waiting for your answer or approval, or a
  program rang the terminal bell.

You don't need to change any Claude Code or Codex settings. It takes about two
seconds to show, and a project that is open in another terminal isn't mentioned.

A project that rang also moves to the top of the menu. Opening it takes you to the
window that rang, and visiting that window clears the alert. To be told when a long
command ends, ring the bell after it:

```sh
make test; printf '\a'
```

In `~/.config/mtxsave/tmux.conf` you can move alerts, which normally go at the
start of `status-right`, by placing `#{@mtxsave_alerts}` in `status-right`
yourself, or turn them off with `set -g bell-action none`.

### Claude Code conversations

Panes that were running Claude Code reopen the same conversation when a project is
restored, each its own, with options such as `--model`. It waits for you: nothing
is sent. A prompt given on the command line isn't repeated. Turn this off with
`claude_sessions = false`.

If Claude Code was started with an option that mtxsave doesn't know, it comes back
without `--dangerously-skip-permissions`, `--permission-mode` and `--allowedTools`.
A `CLAUDE_CONFIG_DIR` set only for that command isn't kept, so set it in your
shell's startup file instead.

This uses files that Claude Code keeps in `~/.claude/sessions`. If a future
version changes them, those panes open as a shell.

### Codex conversations

Panes that were running Codex reopen the same conversation too, with options such
as `--model`. Nothing is sent, and a prompt given on the command line isn't
repeated. Turn this off with `codex_sessions = false`.

Codex doesn't say which conversation a terminal has open, so mtxsave looks for the
name in the terminal's title, and else for the only conversation started in that
folder since. If that doesn't settle it, the pane opens Codex's own list, where you
choose. This uses files that Codex keeps in `~/.codex/sessions`.

If Codex was started with an option that mtxsave doesn't know, it comes back without
those that skip approvals or the sandbox. Conversations opened with `--cloud` or
`--remote` aren't reopened. A `CODEX_HOME` set only for that command isn't kept.

## Saving

Projects are saved when you detach or switch, press `prefix C-s`, or run
`mtxsave save`. Each save is checked, and a failed one keeps the previous
snapshot.

### Recovering one window

Closed your editor while a build is running in another window? Press `prefix U`
or run `mtxsave recover`. Windows missing from the current session come first.
Type to search and press Enter to recover. The keys are those of the project menu.
The preview shows the save time, session, and each pane's program and directory.

If you know the name, `mtxsave recover code` finds the newest save containing
`code`, even if you've saved again since closing it. Use
`mtxsave recover code --at 13` for a specific version. If several windows in
that save have the same name, `mtxsave recover --at 13` lets you choose one.

Recovery adds a window to the running session. An existing `code` stays open
and the new copy is named `code-recovered`. The layout, pane titles, working
directories, active pane, and zoom come back. Programs restart under the same
rules as a full restore, except that a Claude Code or Codex conversation already open in
a terminal isn't opened twice: its pane gets a shell. Other panes keep running and the saved history stays
unchanged. Terminal text is available only for the save it was captured with.

From another terminal, `mtxsave recover code --project myapp` adds the window
in the background. The popup needs tmux 3.2 or newer. On older versions,
run `mtxsave recover` in a pane.

### Going back to an earlier save

`mtxsave history` lists how a project looked before.

```
* 14  2026-12-27 17:31  code, server
  13  2026-12-27 15:02  code (3 panes), server, logs
  12  2026-12-26 18:40  code (3 panes), server
```

`mtxsave open --at 13` goes back to the second one. If the project is running, it
is saved and stopped first, so you can always return to where you were. `*` marks
the save that opening the project restores.

Only saves that differ from the previous one are listed. They are kept for 30
days, or longer with `set -g @resurrect-delete-backup-after 90` in
`~/.config/mtxsave/tmux.conf`. The text on screen is only kept for the last save.

### Terminal output

Saves include the text of each pane, so a restored project shows what was there,
above a line with the date. That is as much as tmux keeps (`history-limit`, 2,000
lines by default), up to 5,000 lines. This text is in
`~/.local/state/mtxsave`, in files only you can read. If a project prints
secrets, set `terminal_output = false` in its configuration; the next save
deletes what was stored. Text isn't kept for tmux sessions with `/` or `'` in
their name.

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

`mtxsave update` installs the newest release over the one you have, and gives
running projects its new keys and settings. It works from inside a project, and
closes nothing. It needs `curl`, and an install you can write to, such as
`~/.local`. Versions before 0.15.0 don't have it: run the install command once.

Upgrading from 0.2 or earlier, when the tool was called `work`, moves your
projects automatically the first time you run mtxsave.

## Requirements

- The release binaries need glibc 2.34 or newer (Ubuntu 22.04, Debian 12, Fedora 35).
- Use tmux 3.2 or newer. With 3.0 and 3.1 the menu is a plain list, some alerts
  are missed, and switching projects doesn't save the one you leave.
- Building from source needs a C++20 compiler. Use `make install PREFIX=/usr/local` for another location. CMake also works.
