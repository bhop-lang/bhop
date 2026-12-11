" Run in a clean Neovim session with the plugin on runtimepath.
set nomore noswapfile hidden
let s:runtime = fnamemodify(expand('<sfile>:p'), ':h:h')
execute 'set runtimepath^=' . fnameescape(s:runtime)
set noexpandtab shiftwidth=2 softtabstop=2 tabstop=8 noautoindent nosmartindent
filetype plugin on

try
  enew!
  setfiletype bhop
  call assert_equal([1, 4, 4, 4, 1, 1],
        \ [&l:expandtab, &l:shiftwidth, &l:softtabstop, &l:tabstop, &l:autoindent, &l:smartindent])
  call assert_equal([0, 2, 2, 8, 0, 0],
        \ [&g:expandtab, &g:shiftwidth, &g:softtabstop, &g:tabstop, &g:autoindent, &g:smartindent])
  " Exercise actual editing: nesting, a closing brace and an inserted Tab.
  execute "normal! ifn main() {\<CR>let x = 1;\<CR>if (x > 0) {\<CR>return;\<CR>}\<CR>}\<Esc>"
  call assert_equal(['fn main() {', '    let x = 1;', '    if (x > 0) {',
        \ '        return;', '    }', '}'], getline(1, '$'))
  enew!
  setfiletype bhop
  execute "normal! i\<Tab>value\<Esc>"
  call assert_equal('    value', getline(1))
  " Re-sourcing is idempotent; settings remain buffer-local and user-editable.
  setlocal shiftwidth=3
  runtime ftplugin/bhop.vim
  call assert_equal(3, &l:shiftwidth)
  setlocal filetype=text
  call assert_equal([0, 2, 2, 8, 0, 0],
        \ [&l:expandtab, &l:shiftwidth, &l:softtabstop, &l:tabstop, &l:autoindent, &l:smartindent])
  enew!
  setfiletype text
  call assert_equal([0, 2, 2, 8, 0, 0],
        \ [&l:expandtab, &l:shiftwidth, &l:softtabstop, &l:tabstop, &l:autoindent, &l:smartindent])
  call assert_equal(0, exists(':BhopFmt'))

  " Exercise :BhopFmt and formatprg when bootstrap/build/bhopc is built.
  let s:repo = fnamemodify(s:runtime, ':h:h')
  let s:bhopc = s:repo . '/bootstrap/build/bhopc'
  if executable(s:bhopc)
    let g:bhop_compiler = s:bhopc
    enew!
    setfiletype bhop
    call assert_equal(2, exists(':BhopFmt'))
    call assert_match('fmt --stdin$', &l:formatprg)
    call setline(1, ['pub fn main(){let x=1;}'])
    BhopFmt
    call assert_equal(['pub fn main() { let x = 1; }'], getline(1, '$'))
    " Syntax error leaves the buffer untouched.
    call setline(1, ['pub fn main( {'])
    silent! BhopFmt
    call assert_equal(['pub fn main( {'], getline(1, '$'))
    " Opt-in format on save (g:bhop_fmt_autosave = 1).
    let s:tmpfile = tempname() . '.bhop'
    let g:bhop_fmt_autosave = 1
    execute 'edit ' . fnameescape(s:tmpfile)
    call setline(1, ['pub fn main(){let y=2;}'])
    write
    call assert_equal(['pub fn main() { let y = 2; }'], getline(1, '$'))
    call delete(s:tmpfile)
    unlet g:bhop_fmt_autosave
    unlet g:bhop_compiler
  endif
catch
  call add(v:errors, v:exception . ' at ' . v:throwpoint)
endtry
if !empty(v:errors)
  for error in v:errors | echoerr error | endfor
  cquit 1
endif
echo 'BunnyHopper indentation tests passed'
qa!
