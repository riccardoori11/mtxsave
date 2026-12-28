# Fish completion for mtxsave.

function __mtxsave_project_names
    set -q HOME; or return
    set -l config_dir
    if set -q MTXSAVE_CONFIG_HOME; and test -n "$MTXSAVE_CONFIG_HOME"
        set config_dir $MTXSAVE_CONFIG_HOME
    else if set -q XDG_CONFIG_HOME; and test -n "$XDG_CONFIG_HOME"
        string match -q '/*' -- $XDG_CONFIG_HOME; or return
        set config_dir $XDG_CONFIG_HOME/mtxsave
    else
        set config_dir $HOME/.config/mtxsave
    end
    for file in $config_dir/projects/*.conf
        test -f $file; or continue
        string replace -r '^.*/(.*)\.conf$' '$1' -- $file |
            string match -r '^[a-zA-Z0-9][a-zA-Z0-9_-]{0,47}$'
    end
end

# True when the command line is `mtxsave CMD` followed only by options.
function __mtxsave_wants_project
    set -l tokens (commandline -opc)
    set -e tokens[1..2]
    for token in $tokens
        string match -q -- '-*' $token; or return 1
        test "$token" = --all; and return 1
    end
    return 0
end

set -l commands open menu save stop kill new init adopt branch history recover rename delete list config update help

complete -c mtxsave -f
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -l help -d 'Show help'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -l version -d 'Show the version'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a open -d 'Reconnect, restore, or create, then attach'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a menu -d 'Pick a project to switch to, from inside one'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a save -d 'Save a running project'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a stop -d 'Save a project, then stop it'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a kill -d 'Stop a project server without saving'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a new -d 'Create a project step by step, then open it'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a init -d 'Create a project configuration'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a adopt -d 'Create a project from this tmux session'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a branch -d 'Open a git branch in a workspace of its own'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a history -d 'List the earlier saves of a project'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a recover -d 'Recover a window in a running project'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a rename -d 'Rename a stopped project'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a delete -d 'Delete a project configuration'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a list -d 'List projects and their state'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a config -d 'Print the configuration path'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a update -d 'Install the newest version'
complete -c mtxsave -n "not __fish_seen_subcommand_from $commands" -a help -d 'Show help'

complete -c mtxsave -n '__fish_seen_subcommand_from open' -l no-attach -d 'Start or restore without attaching'
complete -c mtxsave -n '__fish_seen_subcommand_from open' -l fresh -d 'Build from the configuration'
complete -c mtxsave -n '__fish_seen_subcommand_from open' -l at -x -d 'Go back to an earlier save'
complete -c mtxsave -n '__fish_seen_subcommand_from history' -l all -d 'Include the oldest ones'
complete -c mtxsave -n '__fish_seen_subcommand_from recover' -l at -x -d 'Use this save number'
complete -c mtxsave -n '__fish_seen_subcommand_from recover' -l project -x -a '(__mtxsave_project_names)' -d 'Running project'
complete -c mtxsave -n '__fish_seen_subcommand_from save' -l quiet -d 'Print nothing on success'
complete -c mtxsave -n '__fish_seen_subcommand_from save; and __mtxsave_wants_project' -l all -d 'Save every running project'
complete -c mtxsave -n '__fish_seen_subcommand_from stop; and __mtxsave_wants_project' -l all -d 'Stop every running project'

complete -c mtxsave -n '__fish_seen_subcommand_from open save stop kill history rename delete config; and __mtxsave_wants_project' \
    -a '(__mtxsave_project_names)' -d Project

# mtxsave init NAME --root DIRECTORY
complete -c mtxsave -n '__fish_seen_subcommand_from init' -l root -r -a '(__fish_complete_directories)' -d 'Project root'
