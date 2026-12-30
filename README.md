# mtxsave

Per-project tmux workspaces that survive reboots.





https://github.com/user-attachments/assets/e990d653-bae2-4457-a3f4-1986a9eab272






- **Saves itself.** Detach, reboot, and `mtxsave open NAME` brings back your windows, panes, and what was on screen.
- **Recovers closed windows.** Press `prefix U` to preview a saved window and bring it back while your other jobs keep running.
- **Picks up conversations.** Panes running Claude Code or Codex reopen where you left off.
- **Keeps projects apart.** Each one has its own tmux server.
- **Switches fast.** `prefix C-p` searches your projects, with a live preview of each.
- **Shows what your agents are doing.** The menu says if Claude Code or Codex is working, waiting for you, or done.
- **Tells you when you're needed.** Your status line shows when Claude Code or Codex is done or waiting in another project, or when a bell rings there.

## Install

Needs Linux, `tmux`, and `bash`. To upgrade later, run `mtxsave update`.

```sh
curl -fsSL https://github.com/riccardoori11/mtxsave/releases/latest/download/mtxsave-linux-$(uname -m).tar.gz | tar -xz -C ~/.local
```

Make sure `~/.local/bin` is on your `PATH`. To build from source instead, run
`make && make install` (C++20).

## Older tmux

mtxsave works best with tmux 3.5 or newer (check with `tmux -V`). Before that:

- **Escape is slow in the menu.** tmux waits half a second after the key. To
  shorten it, add `set -sg escape-time 10` to `~/.config/mtxsave/tmux.conf`,
  then stop and reopen your projects.
- **`mtxsave recover` can miss a window** whose name looks like a shell
  variable, such as `$HOME`. Seen on tmux 3.2a.
- **tmux 3.0 and 3.1** show the menu as a plain list, miss some alerts, and don't
  save a project when you switch away from it.

mtxsave is mainly tested on tmux 3.5a, so older versions may have other problems.

## Use

```sh
cd ~/code/myapp
mtxsave init myapp
mtxsave open myapp
```

Detach with `prefix d` to save. Run `mtxsave` to return to your last project,
and press `prefix L` inside one to jump back to the project before it.

| Command | |
| --- | --- |
| `mtxsave open [NAME]` | Open a project, or switch to it |
| `mtxsave new` | Create a project step by step |
| `mtxsave adopt` | Turn the tmux session you're in into a project |
| `mtxsave branch BRANCH` | Open a git branch in its own workspace |
| `mtxsave list` | List projects |
| `mtxsave save [NAME]` | Save now (`prefix C-s`) |
| `mtxsave history [NAME]` | List earlier saves, to go back to one |
| `mtxsave recover [WINDOW]` | Bring back one window from its latest save, or pick one with `prefix U` |
| `mtxsave stop [NAME]` | Save, then shut it down |
| `mtxsave rename OLD NEW` | Rename a stopped project |
| `mtxsave delete NAME` | Delete a stopped project and its snapshots |
| `mtxsave update` | Install the newest version, without closing anything |

## Configure

Set the starting windows and panes in `~/.config/mtxsave/projects/NAME.conf`:

```ini
root = ~/code/myapp

[window code]
pane = nvim

[window server]
pane = npm run dev
pane = npm test -- --watch
```

Apply changes with `mtxsave stop NAME`, then `mtxsave open NAME --fresh`.

See the [reference](docs/reference.md) for all options, alerts, autosave, and
shell completion.

## License

[MIT](LICENSE). Bundles [tmux-resurrect](third_party/tmux-resurrect/LICENSE.md) (MIT).
