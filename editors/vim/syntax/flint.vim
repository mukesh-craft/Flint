" Flint syntax highlighting for Vim and Neovim (Termux-friendly, no plugins).
" Token classes mirror editors/vscode/syntaxes/flint.tmLanguage.json.

if exists("b:current_syntax")
  finish
endif

syntax keyword flintType bool f64 i64 ptr str
syntax keyword flintKeyword and break continue def elif else enum extern
      \ fn for if import in let match mut not or parallel python return
      \ struct try var while
syntax keyword flintBoolean true false
syntax keyword flintConstant self this

syntax match flintComment "#.*$" contains=@Spell
syntax match flintComment "//.*$" contains=@Spell
syntax region flintComment start="/\*" end="\*/" contains=@Spell

syntax region flintString start=+"+ skip=+\\\\\|\\"+ end=+"+ contains=flintEscape
syntax match flintEscape "\\\\." contained

syntax match flintNumber "\<\(0[xX][0-9a-fA-F_]\+\|0[bB][01_]\+\|\d[\d_]*\(\.\d[\d_]*\)\?\([eE][+-]\?\d[\d_]*\)\?\)\>"
syntax match flintFunction "\<[A-Za-z_][A-Za-z0-9_]*\ze\s*("
syntax match flintBuiltin "\<flint_[A-Za-z0-9_]*\>"
syntax match flintTensor "\<\(ag_\|adam_\)[A-Za-z0-9_]*\>"
syntax match flintType "\<[A-Z][A-Za-z0-9_]*\>"
syntax match flintOperator "\(:=\||>\|->\|\.\.\|==\|!=\|<=\|>=\|<<=\|>>=\|&&\|||\|&=\||=\|\^=\|<<\|>>\|[-+*/%!<>=&|?~^]\)"
syntax match flintPunct "[{}()\[\]:,;.]"

highlight def link flintComment Comment
highlight def link flintString String
highlight def link flintEscape SpecialChar
highlight def link flintNumber Number
highlight def link flintKeyword Keyword
highlight def link flintBoolean Boolean
highlight def link flintConstant Constant
highlight def link flintType Type
highlight def link flintBuiltin Function
highlight def link flintTensor Function
highlight def link flintFunction Function
highlight def link flintOperator Operator
highlight def link flintPunct Delimiter

let b:current_syntax = "flint"
