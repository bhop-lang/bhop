" Loaded after the startup .bhop buffer; no manual runtimepath/plugin sourcing.
try
  call assert_equal('bhop', &filetype)
  call assert_equal('bhop', &syntax)
  call assert_equal('bhop', b:current_syntax)
  call assert_equal('// %s', &l:commentstring)
  call assert_equal([1, 4, 4, 4, 1, 1],
        \ [&l:expandtab, &l:shiftwidth, &l:softtabstop, &l:tabstop, &l:autoindent, &l:smartindent])
  call setline(1, 'fn package_test() {}')
  call assert_equal('bhopDeclaration', synIDattr(synID(1, 1, 1), 'name'))
catch
  call add(v:errors, v:exception . ' at ' . v:throwpoint)
endtry
if !empty(v:errors)
  for error in v:errors | echoerr error | endfor
  cquit 1
endif
echo 'BunnyHopper native package test passed'
qa!
