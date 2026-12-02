# LibConfig

Syntax parser for the [DHOS configuration format](https://git.sr.ht/~slendi/dhos/blob/master/docs/config_format.md)
and its [path format](https://git.sr.ht/~slendi/dhos/blob/master/docs/path_format.md).

`Config::parse(CL::StringView)` returns `CL::Result<Config::Document, Config::Error>`.
The document owns its syntax nodes, but their text views borrow the source. Keep
the source alive and unchanged while using the document or text extracted from it.
Errors include a byte offset and one-based line and column. Nesting is limited
to 128 expressions.

The parser preserves functions, blocks, dotted assignments, arrays, strings,
paths, numbers, durations, member accesses, calls, imports, and `nil`. The root
must be a function with a `lib` argument. It does not evaluate expressions, load
imports, execute builtins, merge blocks, or resolve member references. For example,
`true` is a member reference, not a boolean literal defined by this grammar.

`Document::root` indexes the root node. `Node::first` and `Node::next` link children
and siblings; `Config::none` ends a chain. A function's children are its parameters
and `Node::body` is its expression. An entry's child is its assigned expression;
its text is the dotted member name. A call's first child is its callee, followed
by arguments. An import's children are its path and arguments. Duration nodes
keep the numeric text and unit suffix separately. Strings exclude their quotes;
the specification defines no escape sequences.

The grammar overlaps for bare relative paths and member references. The parser
treats identifier-shaped tokens as member references and slash/colon/hyphen paths
as paths. Use an explicit `./` prefix to disambiguate a relative path. Calls consume
adjacent atomic arguments; parenthesize nested calls. Block assignments end the
preceding call when a member name is followed by `=`. Whitespace and comments do
not otherwise terminate expressions.

Init's service schema is documented in [`notes.md`](../../notes.md#init).
