# Vendored tmux-resurrect

This is an unmodified copy of the runtime files of
[tmux-resurrect](https://github.com/tmux-plugins/tmux-resurrect), under its MIT
license in `LICENSE.md`.

- Upstream commit: `cff343cf9e81983d3da0c8562b01616f12e8d548` (2023-03-06, v4.0.0 plus 18 commits)
- Files: `resurrect.tmux`, `scripts/`, `strategies/`, `save_command_strategies/`, `LICENSE.md`

mtxsave checks every save against the live tmux panes, which depends on how
resurrect behaves, so it uses this tested copy unless `MTXSAVE_RESURRECT_DIR`
points somewhere else. To update it, export the same files from a newer
upstream commit, test saving and restoring, and update the commit above.
