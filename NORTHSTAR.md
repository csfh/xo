# North Star

xo aims to feel effortless to write while running at native speed. You skip type annotations across most of your code, run a file directly, and get machine code from LLVM. Three languages shape how we build it: Julia, Unison, and Erlang.

## Julia: specialize on what gets passed

In Julia, you write plain functions without spelling out every parameter and return type. The compiler waits until a call arrives with concrete argument types, then generates a specialized version for that tuple of types.

xo takes that same approach. The checker records types, resolved symbols, frame slots, and call targets in side tables keyed by AST node id, leaving the syntax tree untouched. `fib(10)` triggers one specialization for `(i64)`. Pass `(i64, i64)` and `(f64, f64)` to an `add(a, b)` helper and you get two tight native versions, without boxing or implicit conversions.

Today, `xo check` uses `fn_key_t` (wrapping the function's AST node id) to key specializations. That keeps the specialization seam small and ready for a content hash later.

## Unison: identify code by what it is

In Unison, a function's identity comes from the hash of its normalized body, excluding variable names, comments, and formatting. Moving a file or renaming a local changes nothing about the compiled artifact.

xo borrows that idea with BLAKE3. Once `xo IR` exists as a stable, typed CFG, we hash each function's normalized IR. The compile cache keys entries by `(content hash, argument types)`. Unchanged functions stay warm on disk and skip recompilation altogether, keeping startup close to instant on repeat runs.

## Erlang: swap code while it runs

In Erlang, callers go through indirection so a new version of a function can replace an old one without restarting the whole program.

xo routes calls through a function-pointer table. When a function's body changes, the compiler builds only the new specialization for that hash and updates the slot in the table. Running code keeps moving while new calls land on the updated definition.

## One backend for running and building

LLVM-C powers both modes from the same specializer and code generator:

- `xo run <file>` compiles into an in-process ORC LLJIT session and runs immediately.
- `xo build <file>` emits a native object file and links it with `cc` or `lld`.

There is no separate interpreter to drift out of sync with the native compiler.

## Pipeline

The compiler stays small, clean-room C23, arena-allocated, and verified with golden tests under ASan and UBSan.

- **v0:** `lex` -> `parse` (AST) -> `check` (name resolution and per-specialization side tables) -> `llvmgen` straight to LLVM-C so [`examples/fib.xo`](examples/fib.xo) runs end-to-end.
- **Later:** insert `xo IR` (a typed CFG) between `check` and `llvmgen` once strings and lists arrive. That layer unlocks scope-arena region inference (with refcounting fallback for values that escape) and gives the BLAKE3 cache a stable form to hash.

## Grammar

```ebnf
(* xo | Language Grammar

   Start at file. Section 1 defines the token grammar; Section 2 defines the
   UTF-8 lexical grammar. This document is the complete, self-contained
   specification for a hand-written lexer and deterministic recursive-descent
   parser. A syntactically valid program can still fail semantic checking.

   EBNF notation
     = defines a rule      ; ends it            , concatenates
     | separates choices   ( ) groups           [ ] means zero or one
     { } means zero or more                     ? ... ? is a special sequence
     rule(S) parameterizes a rule over expression mode S (allowStruct | noStruct)
   Both quote styles enclose literal text. Backslash has no escape meaning.
*)

(* 1. Token grammar

   Names starting with lead denote leaders: a leader character (Section 2)
   read at leader position. Quoted punctuation denotes the same characters
   anywhere else: leadPipe starts a match, while "|" is true or bitwise OR.

   Leader position:
     - A statement, or an arm of a match body, is at leader position when
       its first token is also the first token on its line (the start of
       input, or right after a newline token).
     - At leader position the first token selects the statement: each of
       the eighteen leader characters is its leader, and any other token
       starts an expression statement. At the start of an arm, "$", "!",
       "%", ":", and "|" are arm leaders; "-", "~", and "<" are not, so they
       start the arm's condExprs (-1 {, ~mask {, <i32> 7 {).
     - Anywhere else a leader character is its ordinary token: "-" is
       minus. "$", "#", "@", "?", and "\" have no other use: one that does
       not start its line is an unexpected character, and one that starts a
       line where no statement or arm begins (inside "(", say) is an
       unexpected token for the rule that is reading.
     - Except for "<" and ">", a leader must be followed by trivia, a
       newline, or end of input. A missing separator is diagnosed and the
       leader still selects its statement or arm. An operator that begins
       with a leader character ("||", "&&", "!=", "!==", "<=", ">=", "<<",
       ">>") at statement leader position, or with an arm leader ("||",
       "!=", "!==") at arm leader position, is diagnosed as a leader
       missing its separator and skipped as an error.
     - Whether a line continues the previous statement is decided by the
       grammar alone: a newline is consumed only where nl or sep allows it,
       so a line can continue only after a token that is followed by nl in
       some rule (a binary operator, "=", ",", ":", "(", "[", and so on).
       Otherwise the newline ends the statement and the next line is at
       leader position: after `~ t = a`, a line `- b` is a join, not a
       subtraction.

   Newlines are significant tokens (newline), not skipped trivia. Statements
   are terminated by newline, "}" (closing an enclosing block), or endOfInput.
   No newline may appear between two elements unless nl or sep appears there
   explicitly. In particular, postfix "(", "[", ".", struct "{", and function
   body "{" must appear on the same line as their preceding token, so a line
   beginning with "(", "[", ".", or "{" always starts a new statement.

   Every choice in this grammar is deterministic (LL(1), LL(2), or bounded
   token lookahead where noted). No rule relies on ordered-choice backtracking.
   No comma-separated list permits a trailing comma.
*)

nl            = { newline } ;
sep           = newline, { newline } ;

file          = nl, { statement, ( sep | ? at endOfInput ? ) }, endOfInput ;
block         = "{", nl, { statement, ( sep | ? at "}" ? ) }, "}" ;

(* Dispatched on the first token: each leader selects one statement form;
   any non-leader token starts an expression statement. *)
statement     = tildeStmt | binding | shape | conditional | jump | loop
              | match | spawn | join | effect | import | export | expression ;

(* Assignments and bindings.
   On leadTilde:
     - "." starts a receiver-field assignment.
     - tuplePat followed by "=" starts a mutable tuple destructuring binding/reassignment.
     - ident followed by "." or "[" starts a named-target assignment.
     - ident followed by "=", ",", or statement end starts a mutable binding.
   An empty write index [] is append. A named base or a receiver field
   path may take a write index (`obj[]`, `.a[]`).
   Tuple destructuring (`tuplePat = expression`) is valid on `$` and `~`
   bindings (not `#` constants), supporting `_` discard and nested patterns. *)
tildeStmt     = leadTilde, ( fieldPath, [ writeIndex ], "=", nl, expression
                           | tuplePat, "=", nl, expression, { ",", nl, bindItem }
                           | ident, ( writeTarget, "=", nl, expression
                                    | [ "=", nl, expression ], { ",", nl, bindItem } ) ) ;
writeTarget   = fieldPath, [ writeIndex ] | writeIndex ;
writeIndex    = "[", nl, [ expression, nl ], "]" ;
fieldPath     = fieldAccess, { fieldAccess } ;
fieldAccess   = ".", ident ;
tupleAccess   = ".", digits, [ ".", digits ] ;
path          = ident, { fieldAccess } ;

binding       = ( leadDollar | leadHash ), bindItem, { ",", nl, bindItem } ;
bindItem      = ident, [ "=", nl, expression ]
              | tuplePat, "=", nl, expression ;
tuplePat      = "(", nl, patElem, nl, { ",", nl, patElem, nl }, ")" ;
patElem       = ident | "_" | tuplePat ;
shape         = leadPercent, ident, [ nl, invariantList ], nl, block
              | leadAt, ident, block ;

(* Contracts. Clauses sit inside a comma-separated bracket list between a
   function's ")", a loop header, or a "%" shape name and its "{". Newlines
   are allowed anywhere inside and around `[ ... ]`, and an empty `[]` is
   permitted. "?" is a precondition of a function and an invariant of a loop
   or shape; "^" holds of a returned value and "!" of an error return, where
   a bare receiver "." is that value.

   Decision rules:
     - `[` starts a contract list (rather than an index expression) when its
       first non-newline token is `?`, `^`, `!` followed by a separator, or
       `]` followed (after optional newlines) by `{`.
     - Inside `[ ... ]`, each clause starts with `?`, `^`, or `!` followed by
       a separator and a full expression. *)
contractList  = "[", nl, [ contract, nl, { ",", nl, contract, nl } ], "]" ;
invariantList = "[", nl, [ invariant, nl, { ",", nl, invariant, nl } ], "]" ;
contract      = ( "?" | "^" | "!" ), expression ;
invariant     = "?", expression ;

(* Conditionals, jumps, loops, and matches.
   Condition/header expressions use condExpr (noStruct) so an unparenthesized
   struct literal or function literal cannot steal the following block.
   Parenthesized forms such as (point{ x: 1 }) remain allowed.

   Decision rules:
     - conditional: after leadColon, "{" always starts the else block; any
       other token starts condExpr followed by block.
     - jump: after leadCaret, newline / "}" / endOfInput omits expression.
     - loop: after leadStar, "{" starts an infinite loop; ident followed by
       ":" starts a for-in loop (a newline may follow the colon, before the
       iterated expression); any other token starts condExpr, block. Before
       the block, a bracketed `[? ...]` invariant list may appear on the same
       or a later line.
     - arm: leadDollar / leadBang / leadPercent starts a typed arm; leadColon
       and leadPipe start their respective arms; "_" followed by "{" starts the
       underscore/false arm; any other token starts condExprs, block. At the
       start of an arm, "-", "~", and "<" are not leaders (see Leader
       position above), so -1 {, ~mask {, and <i32> 7 { are condExprs arms. *)
conditional   = leadQuestion, condExpr, block
              | leadColon, [ condExpr ], block ;
jump          = leadBang, expression | leadCaret, [ expression ]
              | leadLt | leadGt ;
loop          = leadStar, ( ( ident | tuplePat ), ":", nl, condExpr | [ condExpr ] ),
                [ nl, invariantList ], nl, block ;

match         = leadPipe, condExpr, "{", nl, { arm, ( sep | ? at "}" ? ) }, "}" ;
arm           = ( leadDollar | leadBang | leadPercent ), ident, block
              | leadColon, block
              | leadPipe, block
              | "_", block
              | condExprs, block ;

(* Tasks and effects.
   Decision rules:
     - resultName: ident followed by "=" (not "==" or "===").
     - taskClosure: "(" followed (after nl) by ")" (and then "[" or "{").
     - block vs expression: "{" always selects block, never an object literal.
     - unbound spawn: when not resultName, taskClosure, or block, the parser
       reads a complete expression and requires its outermost operation to be
       a call (matching spawnCall). A shorter call prefix does not qualify. *)
spawn         = leadPlus, ( resultName, ( taskClosure | block | expression )
                          | taskClosure | block | spawnCall ) ;
spawnCall     = atom(allowStruct), callStep, { callStep } ;
callStep      = { fieldAccess | indexAccess }, arguments ;
taskClosure   = "(", nl, ")", [ "[", nl, [ paramList ], "]" ], block ;
join          = leadMinus, [ resultName ], ( block | expression ) ;
effect        = leadAmpersand, [ resultName ], block ;
resultName    = ident, "=" ;

(* Imports, exports, and comma-separated lists.
   A dotted host such as github.com is one segment. *)
import        = leadSlash, segment, { "/", segment } ;
segment       = ".." | "." | path ;
export        = leadBackslash, names ;
names         = ident, { ",", nl, ident } ;
paramList     = ident, nl, { ",", nl, ident, nl } ;
exprList      = expression, nl, { ",", nl, expression, nl } ;
condExprs     = condExpr, { ",", nl, condExpr } ;

(* Expressions, weakest binding first. Repeated binary operations fold left.
   Comparison and inclusive range each allow one operator per level.
   Newlines are permitted after binary operators for multi-line continuation.

   Expression mode S:
     - allowStruct: full expressions (including namedStruct and function).
     - noStruct:    header expressions before a block; unparenthesized
                    namedStruct and function are disallowed. Expressions inside
                    delimiters (group, arguments, list, indexAccess, object
                    field values) always reset to allowStruct. *)
expression    = expr(allowStruct) ;
condExpr      = expr(noStruct) ;

expr(S)       = logicalAnd(S), { "||", nl, logicalAnd(S) } ;
logicalAnd(S) = bitOr(S), { "&&", nl, bitOr(S) } ;
bitOr(S)      = bitXor(S), { "|", nl, bitXor(S) } ;
bitXor(S)     = bitAnd(S), { "^", nl, bitAnd(S) } ;
bitAnd(S)     = comparison(S), { "&", nl, comparison(S) } ;
comparison(S) = range(S), [ compareOp, nl, range(S) ] ;
compareOp     = "===" | "!==" | "==" | "!=" | "<=" | ">=" | "<" | ">" ;
range(S)      = shift(S), [ "..", nl, shift(S) ] ;
shift(S)      = sum(S), { ( "<<" | ">>" ), nl, sum(S) } ;
sum(S)        = product(S), { ( "+" | "-" ), nl, product(S) } ;
product(S)    = unary(S), { ( "*" | "/" | "%" ), nl, unary(S) } ;

(* After widthTag: number, or "-" followed by number, parses a tagged numeric
   literal such as <i32> -7; any other token parses a cast of unary(S).
   Recognized tags are i8/i16/i32/i64, ui8/ui16/ui32/ui64, byte, f32, f64.
   The parser preserves unknown names for diagnostics. The closing ">" of
   the tag does not end the statement, so newlines may sit between the tag
   and the number or operand. *)
unary(S)      = ( "-" | "!" | "~" ), unary(S)
              | widthTag, nl, ( [ "-" ], number | unary(S) )
              | postfix(S) ;
widthTag      = "<", ident, ">" ;

(* All postfix suffixes require the opening "(", ".", or "[" on the same line
   (no intervening newline). *)
postfix(S)    = atom(S), { suffix } ;
suffix        = arguments | fieldAccess | tupleAccess | indexAccess ;
indexAccess   = "[", nl, expression, nl, "]" ;
arguments     = "(", nl, [ exprList ], ")" ;

(* Atom decision rules:
     - "(" in allowStruct: scan forward over nl and an optional paramList; if
       that reaches ")" immediately followed on the same line by "{", parse
       function; otherwise parse group. In noStruct, "(" always parses group.
     - ident in allowStruct: parse path (same-line field accesses); if the next
       token on the same line is "{", parse object to form namedStruct;
       otherwise leave the path as ident / field-access chain for postfix.
       In noStruct, ident never consumes "{".
     - ".": if the next token on the same line is ident, consume it as part of
       receiver; otherwise emit a bare receiver ".".
     - All other alternatives have disjoint leading tokens. *)
atom(allowStruct) = function | pathExpr(allowStruct) | object | list | group
                  | number | duration | string | bytes | locator
                  | "|" | "_" | receiver ;
atom(noStruct)    = pathExpr(noStruct) | object | list | group
                  | number | duration | string | bytes | locator
                  | "|" | "_" | receiver ;

(* When object is present, pathExpr(allowStruct) forms a namedStruct. *)
pathExpr(allowStruct) = path, [ object ] ;
pathExpr(noStruct)    = ident ;

function      = "(", nl, [ paramList ], ")", [ nl, contractList ], nl, block ;
object        = "{", nl, [ field, nl, { ",", nl, field, nl } ], "}" ;
field         = ident, ":", nl, expression ;
list          = "[", nl, [ exprList ], "]" ;
group         = "(", nl, expression, nl, [ ",", nl, exprList ], ")" ;
receiver      = ".", [ ident ] ;

(* 2. Lexical grammar

   Concatenation now means adjacent characters. Skip trivia between tokens.
   Line breaks (newline) are emitted as tokens, not skipped as trivia.

   A character is a Unicode scalar value encoded as well-formed UTF-8. Inside
   a string or comment, a byte sequence that is not well-formed UTF-8 is a
   lexical error (invalid UTF-8), and a NUL byte anywhere in the input is an
   unexpected character. Outside strings and comments, each byte that starts
   no token is its own unexpected-character error.

   The scan has no context: the same characters always make the same
   tokens, and the longest match wins, e.g. !== before != before !. Leader
   position is a parser rule (Section 1); the lexer produces a leader
   character's token wherever the character appears.
*)

trivia        = " " | tab | comment ;
tab           = ? U+0009 ? ;
newline       = cr, lf | cr | lf ;
cr            = ? U+000D ? ;
lf            = ? U+000A ? ;
comment       = ";", { ? any character except CR or LF ? } ;
endOfInput    = ? end of token stream ? ;

(* Leader characters. Each is one token wherever it appears; Section 1 says
   when it is a leader and what must follow it. "$", "#", "@", "?", and "\"
   are tokens only so the parser can report them; outside leader position
   they are unexpected characters. *)
leadTilde     = "~" ;
leadDollar    = "$" ;
leadHash      = "#" ;
leadPercent   = "%" ;
leadAt        = "@" ;
leadQuestion  = "?" ;
leadColon     = ":" ;
leadBang      = "!" ;
leadCaret     = "^" ;
leadStar      = "*" ;
leadLt        = "<" ;
leadGt        = ">" ;
leadPipe      = "|" ;
leadPlus      = "+" ;
leadMinus     = "-" ;
leadAmpersand = "&" ;
leadSlash     = "/" ;
leadBackslash = "\" ;

(* Consume the longest name. A lone underscore is the false token. *)
ident         = letter, { nameChar } | "_", nameChar, { nameChar } ;
nameChar      = letter | digit | "_" ;
letter        = ? ASCII A-Z or a-z ? ;
digit         = ? ASCII 0-9 ? ;
hexDigit      = digit | ? ASCII A-F or a-f ? ;

(* Scanner boundaries, including permissive digit separators. Prefer a
   radix prefix over decimal 0. A decimal point needs a following digit,
   so 1..3 gives two numbers separated by the range operator. *)
number        = digits, fraction, [ exponent ] | digits, exponent | integer ;
integer       = hexadecimal | binary | digits ;
hexadecimal   = "0", ( "x" | "X" ), { hexDigit | "_" } ;
binary        = "0", ( "b" | "B" ), { "0" | "1" | "_" } ;
digits        = digit, { digit | "_" } ;
fraction      = ".", digits ;
exponent      = ( "e" | "E" ), [ "+" | "-" ], digits ;

(* A matching unit extends an integer to a single duration token.
   Only the one-letter units check for a following name character. *)
duration      = integer, ( "us" | "ms" | ( "s" | "m" | "h" ), unitBoundary ) ;
unitBoundary  = ? lookahead for end of input or a character outside nameChar ? ;

(* An adjacent b or p prefix wins over an identifier. Each literal is
   one token. Rich interpolation such as {name} or {.field} is decoded
   in a later pass after parsing. *)
string        = pure | rich ;
bytes         = "b", string ;
locator       = "p", string ;
pure          = "'", { ? any character except apostrophe, CR or LF ? }, "'" ;
rich          = '"', { richChar | escape }, '"' ;
richChar      = ? any character except double quote, backslash, CR or LF ? ;
escape        = "\", ( "n" | "t" | "r" | "\" | '"' | "{" | "}"
                     | ( "x" | "X" ), hexDigit, hexDigit ) ;
```
