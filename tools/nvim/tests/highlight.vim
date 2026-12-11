" Run: nvim --headless -u NONE -i NONE -n -S tools/nvim/tests/highlight.vim
set nomore noswapfile hidden
let s:runtime = fnamemodify(expand('<sfile>:p'), ':h:h')
let s:repo = fnamemodify(s:runtime, ':h:h')
execute 'set runtimepath^=' . fnameescape(s:runtime)
filetype plugin on
syntax enable

function! s:Code(lines) abort
  enew!
  setfiletype bhop
  call setline(1, a:lines)
endfunction

function! s:Span(lnum, text, group) abort
  let start = stridx(getline(a:lnum), a:text)
  call assert_true(start >= 0, 'Missing test text: ' . a:text)
  if start < 0 | return | endif
  for col in range(start + 1, start + strlen(a:text))
    call assert_equal(a:group, synIDattr(synID(a:lnum, col, 1), 'name'),
          \ printf('line %d col %d in %s', a:lnum, col, getline(a:lnum)))
  endfor
endfunction

function! s:Case(text, token, group) abort
  call s:Code([a:text])
  call s:Span(1, a:token, a:group)
endfunction

try
  " Both BufNewFile and BufRead detect .bhop, without changing explicit filetypes.
  execute 'edit ' . fnameescape(tempname() . '.bhop')
  call assert_equal('bhop', &filetype)
  call assert_equal('bhop', &syntax)
  call assert_equal('bhop', b:current_syntax)
  call assert_equal('// %s', &l:commentstring)
  call assert_equal('s1:/*,mb:*,ex:*/,:///,://', &l:comments)
  call assert_equal(1, count(split(&l:suffixesadd, ','), '.bhop'))
  let options = [&l:commentstring, &l:comments, &l:suffixesadd, &cpo]
  runtime ftplugin/bhop.vim
  runtime syntax/bhop.vim
  call assert_equal(options, [&l:commentstring, &l:comments, &l:suffixesadd, &cpo])
  execute b:undo_ftplugin
  call assert_equal([&g:commentstring, &g:comments, &g:suffixesadd],
        \ [&l:commentstring, &l:comments, &l:suffixesadd])
  enew!
  setfiletype text
  execute 'file ' . fnameescape(tempname() . '.bhop')
  doautocmd BufNewFile
  call assert_equal('text', &filetype)
  " Re-sourcing detection must not accumulate duplicate autocmds.
  let detection = execute('autocmd bhop_filetype')
  runtime ftdetect/bhop.vim
  call assert_equal(detection, execute('autocmd bhop_filetype'))
  enew!
  let globals = [&g:commentstring, &g:comments, &g:suffixesadd, &g:shiftwidth, &g:expandtab]
  execute 'edit ' . fnameescape(s:repo . '/samples/sqlite.bhop')
  call assert_equal('bhop', &filetype)
  call assert_equal(globals, [&g:commentstring, &g:comments, &g:suffixesadd, &g:shiftwidth, &g:expandtab])
  setlocal filetype=
  call assert_equal([&g:commentstring, &g:comments, &g:suffixesadd],
        \ [&l:commentstring, &l:comments, &l:suffixesadd])

  bwipeout!

  " Keywords take priority over call-shaped identifiers, and are case sensitive.
  call s:Case('fn calculate(x: i32) { if (true) { return; } }', 'fn', 'bhopDeclaration')
  call s:Span(1, 'calculate', 'bhopFunction')
  call s:Span(1, 'i32', 'bhopType')
  call s:Span(1, 'if', 'bhopConditional')
  call s:Span(1, 'true', 'bhopBoolean')
  call s:Span(1, 'return', 'bhopStatement')
  call s:Case('assert(x > 0);', 'assert', 'bhopContract')
  call s:Case('kernel? fn f(x: i32) i32 { return x; }', 'kernel?', 'bhopStorage')
  call s:Case('let return_value = false; let IF = null;', 'return_value', '')
  call s:Span(1, 'IF', '')
  call s:Span(1, 'false', 'bhopBoolean')
  call s:Span(1, 'null', 'bhopConstant')
  call s:Case('@when(target.OS == .Linux) import "std/io";', '@when', 'bhopAttribute')
  call s:Case('let scoped = rank + fail_fast + ref + on;', 'scoped', '')
  for word in ['rank', 'fail_fast', 'ref', 'on']
    call s:Span(1, word, '')
  endfor
  call s:Case('fn f(a: [rank 2]f32) {}', 'rank', 'bhopContextual')
  call s:Case('fn f[scoped W: Write](w: mut W) {}', 'scoped', 'bhopContextual')
  call s:Case('scope fail_fast { }', 'fail_fast', 'bhopContextual')

  " Non-nesting comments, documentation comments and contained TODOs.
  call s:Case('// fn "not a string" TODO', 'fn', 'bhopComment')
  call s:Span(1, 'TODO', 'bhopTodo')
  call s:Case('/// fn f() TODO', 'fn', 'bhopDocComment')
  call s:Span(1, 'TODO', 'bhopTodo')
  call s:Code(['/* start', 'fn fake() /* no nesting */ let x = 0;'])
  call s:Span(2, 'fn fake()', 'bhopComment')
  call s:Span(2, 'let', 'bhopDeclaration')
  call s:Case('let TODO = 1;', 'TODO', '')

  " Literal contents suppress comment/operator/keyword rules.
  call s:Case('let s = "fn // /* true"; return;', 'fn // /* true', 'bhopString')
  call s:Span(1, 'return', 'bhopStatement')
  call s:Case('let s = c"fn //";', 'c"fn //"', 'bhopCString')
  call s:Case('let s = b"fn //";', 'b"fn //"', 'bhopByteString')
  call s:Case('let c = ''a'';', '''a''', 'bhopCharacter')
  call s:Case('let c = b''x'';', 'b''x''', 'bhopByteCharacter')
  for escape in ['\n', '\r', '\t', '\0', '\\', '\"', '\''', '\x41', '\u{1F600}']
    call s:Case('let s = "' . escape . '"; return;', escape, 'bhopEscape')
    call s:Span(1, 'return', 'bhopStatement')
  endfor
  call s:Case('"escaped \" quote"; return;', 'quote', 'bhopString')
  call s:Span(1, 'return', 'bhopStatement')
  call s:Case('"backslash \\"; return;', 'return', 'bhopStatement')
  " An unfinished ordinary literal must recover at newline, even after a slash.
  for opening in ['"', 'c"', 'b"', '''', 'b''']
    call s:Code([opening . 'unfinished\', 'let recovered = 1;'])
    call s:Span(2, 'let', 'bhopDeclaration')
  endfor
  call s:Case('nameb"text"', 'nameb', '')
  call s:Span(1, '"text"', 'bhopString')
  call s:Case('namer"text"', 'namer', '')

  " Raw strings: exact arbitrary hash delimiter, multiline, no escapes.
  call s:Case('r"fn // \n"; return;', 'fn // \n', 'bhopRawString')
  call s:Span(1, 'return', 'bhopStatement')
  for hashes in [1, 2, 12]
    let fence = repeat('#', hashes)
    call s:Code(['let s = r' . fence . '"start',
          \ 'fn // \n "' . repeat('#', hashes - 1) . ' not closed',
          \ 'end"' . fence . '; return;'])
    call s:Span(2, 'fn // \n', 'bhopRawString')
    call s:Span(2, 'not closed', 'bhopRawString')
    call s:Span(3, 'end', 'bhopRawString')
    call s:Span(3, 'return', 'bhopStatement')
  endfor
  call s:Code(['r#"unterminated', 'let not_code = 1;'])
  call s:Span(2, 'let not_code', 'bhopRawString')
  call s:Code(['r#"start'] + repeat(['fn /* still raw */'], 600) + ['end"#; return;'])
  " Query far into the file first, exercising synchronization.
  call s:Span(601, 'fn /* still raw */', 'bhopRawString')
  call s:Span(602, 'return', 'bhopStatement')

  " Number boundaries must not consume ranges, methods or tuple projections.
  for number in ['0', '1_000', '0xFF_FF', '0o7_55', '0b10_01']
    call s:Case('let x = ' . number . ';', number, 'bhopNumber')
  endfor
  for number in ['1.0', '1e9', '1E+9', '2.5e-3', '1_000.2_5', '0x1.8p3', '0xA_B.C_Dp-2']
    call s:Case('let x = ' . number . ';', number, 'bhopFloat')
  endfor
  for text in ['1..2', '1..=2', '1.max()', '0xFF.max()', 't.0.1', 't?.0.1', '1.', '.5']
    call s:Code([text])
    for col in range(1, strlen(text))
      let group = synIDattr(synID(1, col, 1), 'name')
      call assert_notequal('bhopFloat', group, 'Not a float: ' . text)
      if text[col - 1] == '.'
        call assert_equal('bhopOperator', group, text)
      endif
    endfor
  endfor
  call s:Case('1..2.5', '2.5', 'bhopFloat')
  call s:Case('1..0x1.8p3', '0x1.8p3', 'bhopFloat')
  for name in ['f32x3', 'u8x16', 'i128x64', 'usizex8', 'f64x3x4', 'StringBuilder', 'IoError', 'Sender', 'Receiver']
    call s:Case('let x: ' . name . ';', name, 'bhopType')
  endfor
  for name in ['raw_slice', 'unshare', 'swap', 'parse_int', 'all', 'blend']
    call s:Case(name . '(x);', name, 'bhopBuiltin')
  endfor
  call s:Case('let x: f32x3x3x3;', 'f32x3x3x3', '')

  " Keep the reserved-word inventory aligned with the compiler lexer.
  let tokens = join(readfile(s:repo . '/bootstrap/src/token.h'), "\n")
  let offset = 0
  let reserved_count = 0
  while 1
    let keyword = matchstrpos(tokens, 'X([A-Z_]\+, "\zs[A-Za-z_]\+\ze")', offset)
    if keyword[1] < 0 | break | endif
    call s:Code([keyword[0]])
    call assert_match('^bhop', synIDattr(synID(1, 1, 1), 'name'), keyword[0])
    let offset = keyword[2]
    let reserved_count += 1
  endwhile
  call assert_true(reserved_count > 0, 'Expected reserved words in token.h')

  " A theme/user link defined in advance wins over the plugin's default link.
  highlight! link bhopNumber Error
  call s:Code(['123'])
  call assert_equal('Error', synIDattr(synIDtrans(synID(1, 1, 1)), 'name'))
  " Smoke-load real samples and force syntax evaluation, without running code.
  let samples = glob(s:repo . '/samples/**/*.bhop', 0, 1)
  call assert_true(len(samples) > 0, 'Expected repository samples')
  for sample in samples
    execute 'edit! ' . fnameescape(sample)
    call assert_equal('bhop', &filetype, sample)
    for lnum in range(1, line('$'))
      call synID(lnum, max([1, strlen(getline(lnum))]), 1)
    endfor
  endfor
catch
  call add(v:errors, v:exception . ' at ' . v:throwpoint)
endtry
if !empty(v:errors)
  for error in v:errors | echoerr error | endfor
  cquit 1
endif
echo 'BunnyHopper runtime tests passed'
qa!
