export module LibConfig;

import CommonLib;

export namespace Config {

constexpr usize none { ~usize {} };
enum class Kind {
	Function,
	Block,
	Entry,
	Array,
	Path,
	String,
	Number,
	Duration,
	Member,
	Call,
	Import,
	Nil
};
enum class ErrorCode {
	UnexpectedToken,
	UnterminatedString,
	ExpectedValue,
	ExpectedIdentifier,
	ExpectedEquals,
	ExpectedClosingDelimiter,
	ExpectedFunction,
	ExpectedLibArgument,
	TrailingInput,
	NestingLimit,
	OutOfMemory
};

struct Error {
	ErrorCode code {};
	usize offset {};
	usize line { 1 };
	usize column { 1 };
};

struct Node {
	Kind kind {};
	CL::StringView text {};
	CL::StringView suffix {};
	usize offset {};
	usize first { none };
	usize next { none };
	usize body { none };
};

struct Document {
	CL::ArrayList<Node> nodes {};
	usize root { none };

	auto get(usize index) const -> Node const & { return nodes[index]; }
};

auto parse(CL::StringView source) -> CL::Result<Document, Error>;

}
