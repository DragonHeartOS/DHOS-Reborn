module LibConfig;

import CommonLib;

namespace {

using Config::Kind;
using Config::none;

enum class TokenKind {
	End,
	Word,
	String,
	Number,
	Duration,
	Path,
	OpenBlock,
	CloseBlock,
	OpenArray,
	CloseArray,
	OpenGroup,
	CloseGroup,
	Equals,
	Invalid
};
struct Token {
	TokenKind kind {};
	CL::StringView text {};
	CL::StringView suffix {};
	usize offset {};
};

auto letter(char c) -> bool
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
auto digit(char c) -> bool { return c >= '0' && c <= '9'; }
auto identifier(char c) -> bool { return letter(c) || digit(c) || c == '_'; }

struct Parser {
	CL::StringView source;
	Config::Document document {};
	Config::Error error {};
	bool failed {};
	usize position {};
	usize depth {};
	Token token {};

	void fail(Config::ErrorCode code, usize offset)
	{
		if (failed)
			return;
		failed = true;
		error.code = code;
		error.offset = offset;
		for (usize i {}; i < offset; ++i) {
			if (source.data()[i] == '\n') {
				++error.line;
				error.column = 1;
			} else {
				++error.column;
			}
		}
	}

	auto slice(usize start, usize end) const -> CL::StringView
	{
		return { source.data() + start, end - start };
	}

	auto lex() -> Token
	{
		while (position < source.size()) {
			auto c { source.data()[position] };
			if (c == '#') {
				while (
				    position < source.size() && source.data()[position] != '\n')
					++position;
			} else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
				++position;
			} else {
				break;
			}
		}
		auto const start { position };
		if (position == source.size())
			return { TokenKind::End, {}, {}, start };
		auto const c { source.data()[position++] };
		TokenKind kind {};
		switch (c) {
		case '{':
			kind = TokenKind::OpenBlock;
			break;
		case '}':
			kind = TokenKind::CloseBlock;
			break;
		case '[':
			kind = TokenKind::OpenArray;
			break;
		case ']':
			kind = TokenKind::CloseArray;
			break;
		case '(':
			kind = TokenKind::OpenGroup;
			break;
		case ')':
			kind = TokenKind::CloseGroup;
			break;
		case '=':
			kind = TokenKind::Equals;
			break;
		case '\'':
		case '"': {
			while (position < source.size() && source.data()[position] != c)
				++position;
			if (position == source.size()) {
				fail(Config::ErrorCode::UnterminatedString, start);
				return { TokenKind::Invalid, {}, {}, start };
			}
			auto const text { slice(start + 1, position++) };
			return { TokenKind::String, text, {}, start };
		}
		default: {
			while (position < source.size()) {
				auto const next { source.data()[position] };
				if (next == ' ' || next == '\t' || next == '\r' || next == '\n'
				    || next == '#' || next == '{' || next == '}' || next == '['
				    || next == ']' || next == '(' || next == ')' || next == '='
				    || next == '\'' || next == '"')
					break;
				++position;
			}
			auto const text { slice(start, position) };
			bool path {};
			for (usize i {}; i < text.size(); ++i)
				path |= text.data()[i] == '/' || text.data()[i] == ':'
				    || text.data()[i] == '-';
			if (path) {
				bool valid { true };
				bool colon {};
				bool slash {};
				for (usize i {}; i < text.size(); ++i) {
					auto const ch { text.data()[i] };
					if (ch == ':') {
						valid &= !colon && !slash && i && i + 1 < text.size()
						    && text.data()[i + 1] == '/';
						colon = true;
					} else if (ch == '/') {
						valid &= i && text.data()[i - 1] != '/';
						slash = true;
					} else {
						valid &= letter(ch) || digit(ch) || ch == '_'
						    || ch == '-' || ch == '.' || ch == '/';
					}
				}
				return { valid ? TokenKind::Path : TokenKind::Invalid, text, {},
					start };
			}
			if (digit(c)) {
				usize i {};
				while (i < text.size()
				    && (digit(text.data()[i]) || text.data()[i] == '_'))
					++i;
				if (i < text.size() && text.data()[i] == '.') {
					++i;
					if (i == text.size() || !digit(text.data()[i]))
						return { TokenKind::Invalid, text, {}, start };
					while (i < text.size()
					    && (digit(text.data()[i]) || text.data()[i] == '_'))
						++i;
				}
				auto const suffix { CL::StringView {
					text.data() + i, text.size() - i } };
				if (suffix.is_empty())
					return { TokenKind::Number, text, {}, start };
				constexpr char const *units[] { "ms", "s", "us", "m", "h", "d",
					"y", "dec" };
				for (auto unit : units) {
					if (suffix == CL::StringView { unit })
						return { TokenKind::Duration, { text.data(), i },
							suffix, start };
				}
				return { TokenKind::Invalid, text, {}, start };
			}
			bool valid { letter(c) };
			bool component { false };
			for (usize i {}; i < text.size(); ++i) {
				auto const ch { text.data()[i] };
				if (ch == '.') {
					valid &= component;
					component = false;
				} else {
					valid &= component ? identifier(ch) : letter(ch);
					component = true;
				}
			}
			return { valid && component ? TokenKind::Word : TokenKind::Invalid,
				text, {}, start };
		}
		}
		return { kind, slice(start, position), {}, start };
	}

	void advance() { token = lex(); }
	auto add(Kind kind, Token const &value) -> usize
	{
		if (failed)
			return none;
		auto const size { document.nodes.size() };
		if ((size == 0 || (size & (size - 1)) == 0)
		    && document.nodes.reserve(size ? size * 2 : 16).is_err()) {
			fail(Config::ErrorCode::OutOfMemory, value.offset);
			return none;
		}
		auto const index { document.nodes.size() };
		document.nodes.push(
		    Config::Node { kind, value.text, value.suffix, value.offset });
		return index;
	}
	void append(usize parent, usize child, usize &last)
	{
		if (parent == none || child == none)
			return;
		if (last == none)
			document.nodes[parent].first = child;
		else
			document.nodes[last].next = child;
		last = child;
	}
	auto starts_value() const -> bool
	{
		return token.kind == TokenKind::Word || token.kind == TokenKind::String
		    || token.kind == TokenKind::Number
		    || token.kind == TokenKind::Duration
		    || token.kind == TokenKind::Path
		    || token.kind == TokenKind::OpenBlock
		    || token.kind == TokenKind::OpenArray
		    || token.kind == TokenKind::OpenGroup;
	}
	auto assignment_ahead() -> bool
	{
		if (token.kind != TokenKind::Word)
			return false;
		auto const saved { position };
		auto const next { lex() };
		position = saved;
		return next.kind == TokenKind::Equals;
	}
	auto value(bool allow_call = true) -> usize
	{
		if (++depth > 128) {
			fail(Config::ErrorCode::NestingLimit, token.offset);
			--depth;
			return none;
		}
		auto const current { token };
		usize node { none };
		if (current.kind == TokenKind::OpenBlock
		    || current.kind == TokenKind::OpenArray) {
			bool const block { current.kind == TokenKind::OpenBlock };
			node = add(block ? Kind::Block : Kind::Array, current);
			advance();
			usize last { none };
			auto const closing { block ? TokenKind::CloseBlock
				                       : TokenKind::CloseArray };
			while (!failed && token.kind != closing) {
				if (token.kind == TokenKind::End) {
					fail(Config::ErrorCode::ExpectedClosingDelimiter,
					    token.offset);
					break;
				}
				usize child { none };
				if (block && assignment_ahead()) {
					child = add(Kind::Entry, token);
					advance();
					advance();
					auto const expression { value() };
					if (!failed)
						document.nodes[child].first = expression;
				} else if (!block || token.kind == TokenKind::OpenGroup) {
					child = value();
				} else {
					fail(Config::ErrorCode::ExpectedEquals, token.offset);
				}
				append(node, child, last);
			}
			if (!failed)
				advance();
		} else if (current.kind == TokenKind::OpenGroup) {
			advance();
			node = value();
			if (token.kind != TokenKind::CloseGroup)
				fail(Config::ErrorCode::ExpectedClosingDelimiter, token.offset);
			else
				advance();
		} else if (current.kind == TokenKind::Word
		    && current.text == CL::StringView { "fn" }) {
			node = add(Kind::Function, current);
			advance();
			usize last { none };
			while (token.kind == TokenKind::Word && !failed) {
				for (usize i {}; i < token.text.size(); ++i) {
					if (token.text.data()[i] == '.')
						fail(Config::ErrorCode::ExpectedIdentifier,
						    token.offset);
				}
				append(node, add(Kind::Member, token), last);
				advance();
			}
			if (token.kind != TokenKind::Equals)
				fail(Config::ErrorCode::ExpectedEquals, token.offset);
			else {
				advance();
				auto const body { value() };
				if (!failed)
					document.nodes[node].body = body;
			}
		} else if (current.kind == TokenKind::Word
		    && current.text == CL::StringView { "import" }) {
			node = add(Kind::Import, current);
			advance();
			usize last { none };
			if (token.kind != TokenKind::Path && token.kind != TokenKind::Word)
				fail(Config::ErrorCode::UnexpectedToken, token.offset);
			else {
				append(node, add(Kind::Path, token), last);
				advance();
				while (!failed && starts_value() && !assignment_ahead())
					append(node, value(false), last);
			}
		} else if (current.kind == TokenKind::Word
		    || current.kind == TokenKind::String
		    || current.kind == TokenKind::Path
		    || current.kind == TokenKind::Number
		    || current.kind == TokenKind::Duration) {
			Kind kind { Kind::Member };
			switch (current.kind) {
			case TokenKind::String:
				kind = Kind::String;
				break;
			case TokenKind::Path:
				kind = Kind::Path;
				break;
			case TokenKind::Number:
				kind = Kind::Number;
				break;
			case TokenKind::Duration:
				kind = Kind::Duration;
				break;
			default:
				if (current.text == CL::StringView { "nil" })
					kind = Kind::Nil;
				break;
			}
			node = add(kind, current);
			advance();
			if (kind == Kind::Member && allow_call && starts_value()
			    && !assignment_ahead()) {
				auto const call { add(Kind::Call, current) };
				usize last { none };
				append(call, node, last);
				while (!failed && starts_value() && !assignment_ahead())
					append(call, value(false), last);
				node = call;
			}
		} else {
			fail(Config::ErrorCode::ExpectedValue, token.offset);
		}
		--depth;
		return node;
	}
};

}

auto Config::parse(CL::StringView source) -> CL::Result<Document, Error>
{
	Parser parser { source };
	parser.advance();
	parser.document.root = parser.value();
	if (!parser.failed && parser.token.kind != TokenKind::End)
		parser.fail(ErrorCode::TrailingInput, parser.token.offset);
	if (!parser.failed) {
		auto const &root { parser.document.get(parser.document.root) };
		if (root.kind != Kind::Function)
			parser.fail(ErrorCode::ExpectedFunction, root.offset);
		else {
			bool lib {};
			for (auto argument { root.first }; argument != none;
			    argument = parser.document.get(argument).next)
				lib |= parser.document.get(argument).text
				    == CL::StringView { "lib" };
			if (!lib)
				parser.fail(ErrorCode::ExpectedLibArgument, root.offset);
		}
	}
	if (parser.failed)
		return CL::Result<Document, Error>::Err(parser.error);
	return CL::Result<Document, Error>::Ok(CL::move(parser.document));
}
