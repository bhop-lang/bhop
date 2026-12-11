" Buffer-local editing defaults; users can override these in after/ftplugin.
if exists('b:did_ftplugin')
  finish
endif
let b:did_ftplugin = 1
let s:save_cpo = &cpo
set cpo&vim

setlocal commentstring=//\ %s
setlocal comments=s1:/*,mb:*,ex:*/,:///,://
setlocal suffixesadd+=.bhop
setlocal expandtab shiftwidth=4 softtabstop=4 tabstop=4
setlocal autoindent smartindent

let s:bhopc = get(g:, 'bhop_compiler', 'bhopc')
let &l:formatprg = fnameescape(s:bhopc) . ' fmt --stdin'

function! s:BhopFmt() abort
  let l:cmd = get(g:, 'bhop_compiler', 'bhopc')
  if !executable(l:cmd)
    echohl ErrorMsg
    echomsg 'BhopFmt: compiler not found: ' . l:cmd
    echohl None
    return
  endif
  let l:orig = getline(1, '$')
  let l:input = join(l:orig, "\n") . "\n"
  let l:out = systemlist([l:cmd, 'fmt', '--stdin'], l:input)
  if v:shell_error != 0
    echohl ErrorMsg
    echomsg empty(l:out) ? 'BhopFmt: formatting failed' : l:out[0]
    echohl None
    return
  endif
  if l:out ==# l:orig
    return
  endif
  let l:view = winsaveview()
  if has('nvim')
    call nvim_buf_set_lines(0, 0, -1, v:false, l:out)
  else
    call setline(1, l:out)
    if len(l:out) < len(l:orig)
      call deletebufline(bufnr('%'), len(l:out) + 1, '$')
    endif
  endif
  call winrestview(l:view)
endfunction

command! -buffer BhopFmt call s:BhopFmt()

augroup bhop_fmt_autosave
  autocmd! * <buffer>
  autocmd BufWritePre <buffer> if get(b:, 'bhop_fmt_autosave', get(g:, 'bhop_fmt_autosave', 0)) | call s:BhopFmt() | endif
augroup END

if has('nvim-0.8') && get(b:, 'bhop_lsp', get(g:, 'bhop_lsp', 1)) && executable(s:bhopc) && !empty(expand('%:p'))
  lua << EOF
  local cmd = vim.g.bhop_compiler or 'bhopc'
  local fname = vim.api.nvim_buf_get_name(0)
  if fname ~= '' then
    local root = vim.fs.dirname(vim.fs.find({ 'bhop.manifest', '.git' }, { path = fname, upward = true })[1] or fname)
    vim.lsp.start({
      name = 'bhopc',
      cmd = { cmd, 'lsp' },
      root_dir = root,
    })
  end
EOF
endif

let b:undo_ftplugin = 'setlocal commentstring< comments< suffixesadd< formatprg<'
      \ . ' expandtab< shiftwidth< softtabstop< tabstop< autoindent< smartindent<'
      \ . ' | silent! delcommand -buffer BhopFmt'
      \ . ' | silent! autocmd! bhop_fmt_autosave * <buffer>'

let &cpo = s:save_cpo
unlet s:save_cpo
