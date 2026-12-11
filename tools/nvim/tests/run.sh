#!/bin/sh
# Keep user packages/configuration and editor state out of these tests.
set -eu
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM
export XDG_CONFIG_HOME="$work/config"
export XDG_DATA_HOME="$work/data"
export XDG_STATE_HOME="$work/state"
export XDG_CACHE_HOME="$work/cache"
export NVIM_APPNAME=nvim
export NVIM_LOG_FILE="$work/nvim.log"

nvim --headless -u NONE -i NONE -n -S "$runtime/tests/highlight.vim"
nvim --headless -u NONE -i NONE -n -S "$runtime/tests/indent.vim"

pack_dir="$XDG_DATA_HOME/nvim/site/pack/local/start"
mkdir -p "$pack_dir"
ln -s "$runtime" "$pack_dir/bhop"
printf '%s\n' 'filetype plugin on' 'syntax enable' > "$work/init.vim"
# init.vim enables normal native package loading, unlike -u NONE.
nvim --headless -u "$work/init.vim" -i NONE -n \
  -S "$runtime/tests/package.vim" "$work/new.bhop"
