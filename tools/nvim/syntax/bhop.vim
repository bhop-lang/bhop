" BunnyHopper syntax highlighting. Lexical rules: spec/02-lexical.md and bootstrap/src/token.h.
if exists('b:current_syntax')
  finish
endif
let s:save_cpo = &cpo
set cpo&vim
syntax case match

" Reserved words (bootstrap/src/token.h).
syntax keyword bhopDeclaration const enum fn interface let struct type union var
syntax keyword bhopStorage distinct dyn extern hermetic move mut pub pure shared unsafe
syntax keyword bhopConditional if else match select
syntax keyword bhopRepeat for in parallel while
syntax keyword bhopStatement break continue defer do errdefer return scope spawn
syntax keyword bhopException catch fail try
syntax keyword bhopInclude import
syntax keyword bhopOperator as is not
syntax keyword bhopContract assert
syntax keyword bhopBoolean true false
syntax keyword bhopConstant null
syntax keyword bhopSelf self
syntax keyword bhopType Self

" Primitive and predeclared types; user-defined types need semantic information.
syntax keyword bhopType bool char str cstr void never isize usize
syntax keyword bhopType i8 i16 i32 i64 i128 u8 u16 u32 u64 u128
syntax keyword bhopType f16 bf16 f32 f64 c32 c64 vec mat complex
syntax keyword bhopType c_char c_schar c_uchar c_short c_ushort c_int c_uint
syntax keyword bhopType c_long c_ulong c_longlong c_ulonglong c_size_t c_ssize_t
syntax keyword bhopType c_float c_double c_void
syntax keyword bhopType List Map Set Deque Box StringBuilder Error Utf8Error
syntax keyword bhopType Task Scope SpawnError Range Cancel Ordering Formatter
syntax keyword bhopType Eq Ord Hash Clone Format Encode Decode Plain Send
syntax keyword bhopType Sender Receiver Op Source Sink Read Write File Dir IoError IoKind
syntax match bhopType "\<\%(f16\|bf16\|f32\|f64\|i8\|i16\|i32\|i64\|i128\|isize\|u8\|u16\|u32\|u64\|u128\|usize\)x\%(2\|3\|4\|8\|16\|32\|64\)\>"
syntax match bhopType "\<\%(f16\|bf16\|f32\|f64\)x[234]x[234]\>"

" Call-shaped names are lexical hints, not name resolution.
syntax match bhopFunction "\<[A-Za-z_][A-Za-z0-9_]*\ze\s*("
syntax keyword bhopBuiltin take replace swap share unshare all any blend parse_int parse_float
syntax keyword bhopBuiltin sizeof alignof bitcast ptr_of ptr_cast ptr_to_int int_to_ptr
syntax keyword bhopBuiltin raw_slice raw_slice_mut shared_into_raw shared_from_raw shared_peek_raw
syntax keyword bhopBuiltin panic kprint

" Contextual forms (not globally reserved).
syntax match bhopContextual "\%(\[\)\@<=rank\>\ze\s\+\d"
syntax match bhopContextual "\%(\[\s*\)\@<=scoped\>\ze\s\+[A-Za-z_]"
syntax match bhopContextual "\%(\<scope\>\_s\+\)\@<=fail_fast\>"

syntax match bhopAttribute "@[A-Za-z_][A-Za-z0-9_]*\%(\.[A-Za-z_][A-Za-z0-9_]*\)*"
syntax match bhopOperator "[-+*/%&|^~!=<>?:.]"
syntax match bhopStorage "\<kernel?\="
syntax match bhopDelimiter "[][(){};,]"

" Valid digit separators, bases and exponents. A dot before a number is a
" tuple projection, not the beginning of a float (t.0.1, t?.0.1).
" The lookbehind exempts double dots so 1..2.5 still has a float endpoint.
syntax match bhopNumber "\<\d\%(_\=\d\)*\>"
syntax match bhopNumber "\<0x\x\%(_\=\x\)*\>"
syntax match bhopNumber "\<0o[0-7]\%(_\=[0-7]\)*\>"
syntax match bhopNumber "\<0b[01]\%(_\=[01]\)*\>"
syntax match bhopFloat "\%(\k\|\%(\.\@<!\.\)\)\@<!\d\%(_\=\d\)*\%(\.\d\%(_\=\d\)*\%([eE][+-]\=\d\+\)\=\|[eE][+-]\=\d\+\)\>"
syntax match bhopFloat "\%(\k\|\%(\.\@<!\.\)\)\@<!0x\x\%(_\=\x\)*\.\x\%(_\=\x\)*p[+-]\=\d\+\>"

" Escapes only exist inside ordinary strings/chars, never raw strings.
syntax match bhopEscape +\\\%([nrt0\\"']\|x\x\{2}\|u{\x\+}\)+ contained
syntax region bhopString start=+"+ skip=+\\.+ end=+"+ end=+$+ oneline contains=bhopEscape,@Spell
syntax region bhopCString start=+\<c"+ skip=+\\.+ end=+"+ end=+$+ oneline contains=bhopEscape
syntax region bhopByteString start=+\<b"+ skip=+\\.+ end=+"+ end=+$+ oneline contains=bhopEscape
syntax region bhopCharacter start=+'+ skip=+\\.+ end=+'+ end=+$+ oneline contains=bhopEscape
syntax region bhopByteCharacter start=+\<b'+ skip=+\\.+ end=+'+ end=+$+ oneline contains=bhopEscape
" Capture the exact hash delimiter, without an arbitrary maximum hash count.
syntax region bhopRawString start=+\<r\z(#*\)"+ end=+"\z1+ contains=@Spell

syntax keyword bhopTodo TODO FIXME XXX NOTE contained
syntax region bhopComment start=+//+ end=+$+ contains=bhopTodo,@Spell
syntax region bhopDocComment start=+///+ end=+$+ contains=bhopTodo,@Spell
" Block comments do NOT nest in BunnyHopper.
syntax region bhopComment start=+/\*+ end=+\*/+ contains=bhopTodo,@Spell

highlight default link bhopDeclaration Structure
highlight default link bhopStorage StorageClass
highlight default link bhopConditional Conditional
highlight default link bhopRepeat Repeat
highlight default link bhopStatement Statement
highlight default link bhopException Exception
highlight default link bhopInclude Include
highlight default link bhopContract Keyword
highlight default link bhopBoolean Boolean
highlight default link bhopConstant Constant
highlight default link bhopSelf Identifier
highlight default link bhopType Type
highlight default link bhopFunction Function
highlight default link bhopBuiltin Function
highlight default link bhopContextual Keyword
highlight default link bhopAttribute PreProc
highlight default link bhopOperator Operator
highlight default link bhopDelimiter Delimiter
highlight default link bhopNumber Number
highlight default link bhopFloat Float
highlight default link bhopEscape SpecialChar
highlight default link bhopString String
highlight default link bhopCString String
highlight default link bhopByteString String
highlight default link bhopRawString String
highlight default link bhopCharacter Character
highlight default link bhopByteCharacter Character
highlight default link bhopComment Comment
highlight default link bhopDocComment SpecialComment
highlight default link bhopTodo Todo

" Rescan from the beginning so opening a file midway through a long raw string
" or block comment cannot invent code highlighting. This favors correctness;
" a future parser-based highlighter can provide incremental lexical state.
syntax sync fromstart
let b:current_syntax = 'bhop'
let &cpo = s:save_cpo
unlet s:save_cpo
