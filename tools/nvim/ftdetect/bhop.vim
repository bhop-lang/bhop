" Only fill an unset filetype; explicit user overrides take precedence.
augroup bhop_filetype
  autocmd!
  autocmd BufRead,BufNewFile *.bhop if empty(&l:filetype) | setfiletype bhop | endif
augroup END
