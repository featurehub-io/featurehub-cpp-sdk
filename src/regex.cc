#include "src/regex.h"

#define PCRE2_CODE_UNIT_WIDTH 16
#include <pcre2.h>

#include <algorithm>
#include <map>
#include <set>
#include <utility>

#include "absl/strings/str_format.h"
#include "src/js.h"

namespace featurehub::internal {
namespace {

using Range = std::pair<uint32_t, uint32_t>;
using CharSet = std::vector<Range>;  // inclusive ranges of code units

const CharSet kDigits = {{'0', '9'}};
const CharSet kWord = {{'0', '9'}, {'A', 'Z'}, {'_', '_'}, {'a', 'z'}};
// JavaScript's white space and line terminators.
const CharSet kSpace = {{0x09, 0x0D},     {0x20, 0x20},     {0xA0, 0xA0},
                        {0x1680, 0x1680}, {0x2000, 0x200A}, {0x2028, 0x2029},
                        {0x202F, 0x202F}, {0x205F, 0x205F}, {0x3000, 0x3000},
                        {0xFEFF, 0xFEFF}};
const CharSet kLineEnds = {{0x0A, 0x0A}, {0x0D, 0x0D}, {0x2028, 0x2029}};

CharSet Complement(CharSet set) {
  std::sort(set.begin(), set.end());
  CharSet result;
  uint32_t next = 0;
  for (const auto& [from, to] : set) {
    if (from > next) result.emplace_back(next, from - 1);
    next = std::max(next, to + 1);
  }
  if (next <= 0xFFFF) result.emplace_back(next, 0xFFFF);
  return result;
}

bool IsDigit(char16_t c) { return c >= '0' && c <= '9'; }
bool IsOctal(char16_t c) { return c >= '0' && c <= '7'; }
bool IsLetter(char16_t c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
bool IsNameChar(char16_t c) {
  return IsLetter(c) || IsDigit(c) || c == '_' || c == '$' || c >= 0x80;
}

int HexValue(char16_t c) {
  if (IsDigit(c)) return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Rewrites a JavaScript pattern for PCRE2. The two mostly agree, but PCRE2
// refuses some patterns JavaScript accepts ([\w-.]), gives others another
// meaning (\h, \Z, \s, a{,3}), and has much that JavaScript refuses (a++,
// (?>a), (*ACCEPT)). Character classes are worked out here and written as
// plain ranges.
class Translator {
 public:
  explicit Translator(std::u16string_view pattern) : in_(pattern) {}

  std::optional<std::u16string> Run() {
    CountGroups();
    while (at_ < in_.size() && valid_) Term();
    if (!valid_ || !groups_.empty()) return std::nullopt;
    return out_;
  }

 private:
  enum class Repeatable { kNo, kYes };

  bool At(size_t i, char16_t c) const { return i < in_.size() && in_[i] == c; }
  void Fail() { valid_ = false; }

  void Emit(std::string_view ascii) { out_.append(ascii.begin(), ascii.end()); }
  void EmitChar(uint32_t c) {
    if (c < 0x80 && (IsLetter(static_cast<char16_t>(c)) ||
                     IsDigit(static_cast<char16_t>(c)))) {
      out_.push_back(static_cast<char16_t>(c));
    } else {
      Emit(absl::StrFormat("\\x{%x}", c));
    }
  }
  void EmitSet(const CharSet& set) {
    if (set.empty()) {
      Emit("(?:(?!))");
      return;
    }
    Emit("[");
    for (const auto& [from, to] : set) {
      Emit(absl::StrFormat("\\x{%x}-\\x{%x}", from, to));
    }
    Emit("]");
  }

  // Finds the capturing groups first, as a reference can come before one.
  void CountGroups() {
    bool in_class = false;
    for (size_t i = 0; i < in_.size(); ++i) {
      const char16_t c = in_[i];
      if (c == '\\') {
        ++i;
      } else if (in_class) {
        in_class = c != ']';
      } else if (c == '[') {
        in_class = true;
      } else if (c == '(') {
        if (!At(i + 1, '?')) {
          ++group_count_;
        } else if (At(i + 2, '<') && !At(i + 3, '=') && !At(i + 3, '!')) {
          ++group_count_;
          size_t end = i + 3;
          while (end < in_.size() && IsNameChar(in_[end])) ++end;
          const std::u16string name(in_.substr(i + 3, end - i - 3));
          if (name.empty() || IsDigit(name[0]) || !At(end, '>') ||
              !names_.emplace(name, group_count_).second) {
            Fail();
          }
        }
      }
    }
  }

  void Term() {
    const char16_t c = in_[at_];
    switch (c) {
      case '\\':
        Escape();
        return;
      case '[':
        Class();
        return;
      case '(':
        Open();
        return;
      case ')':
        if (groups_.empty()) return Fail();
        Emit(")");
        ++at_;
        Quantifier(groups_.back());
        groups_.pop_back();
        return;
      case '|':
      case '^':
      case '$':
        out_.push_back(c);
        ++at_;
        Quantifier(Repeatable::kNo);
        return;
      case '.':
        EmitSet(Complement(kLineEnds));
        break;
      case '*':
      case '+':
      case '?':
        return Fail();
      case '{':
        if (BracesLength() > 0) return Fail();
        EmitChar(c);
        break;
      default:
        EmitChar(c);
    }
    ++at_;
    Quantifier(Repeatable::kYes);
  }

  void Open() {
    ++at_;
    if (!At(at_, '?')) {
      Emit("(");
      groups_.push_back(Repeatable::kYes);
    } else {
      ++at_;
      if (At(at_, ':') || At(at_, '=') || At(at_, '!')) {
        Emit("(?");
        out_.push_back(in_[at_++]);
        groups_.push_back(Repeatable::kYes);
      } else if (At(at_, '<') && (At(at_ + 1, '=') || At(at_ + 1, '!'))) {
        Emit("(?<");
        out_.push_back(in_[at_ + 1]);
        at_ += 2;
        groups_.push_back(Repeatable::kNo);
      } else if (At(at_, '<')) {
        at_ = in_.find(u'>', at_);  // CountGroups checked the name
        if (at_ == std::u16string_view::npos) return Fail();
        ++at_;
        Emit("(");
        groups_.push_back(Repeatable::kYes);
      } else {
        return Fail();
      }
    }
    Quantifier(Repeatable::kNo);
  }

  // The length of a {n}, {n,} or {n,m} here, or 0: any other { is itself.
  size_t BracesLength() const {
    size_t i = at_ + 1;
    const size_t digits = i;
    while (i < in_.size() && IsDigit(in_[i])) ++i;
    if (i == digits) return 0;
    if (At(i, ',')) {
      ++i;
      while (i < in_.size() && IsDigit(in_[i])) ++i;
    }
    return At(i, '}') ? i + 1 - at_ : 0;
  }

  // Reads the quantifier that may follow a term. Without one that is
  // repeatable, it is an error for there to be one.
  void Quantifier(Repeatable repeatable) {
    if (at_ >= in_.size()) return;
    const char16_t c = in_[at_];
    size_t length = 0;
    if (c == '*' || c == '+' || c == '?') {
      length = 1;
    } else if (c == '{') {
      length = BracesLength();
    }
    if (length == 0) return;
    if (repeatable == Repeatable::kNo) return Fail();
    out_.append(in_.substr(at_, length));
    at_ += length;
    if (At(at_, '?')) {
      Emit("?");
      ++at_;
    }
    Quantifier(Repeatable::kNo);  // JavaScript has no a++ or a**
  }

  // Reads `count` hex digits at `i`.
  std::optional<uint32_t> Hex(size_t i, size_t count) const {
    if (i + count > in_.size()) return std::nullopt;
    uint32_t value = 0;
    for (size_t j = 0; j < count; ++j) {
      const int digit = HexValue(in_[i + j]);
      if (digit < 0) return std::nullopt;
      value = value * 16 + static_cast<uint32_t>(digit);
    }
    return value;
  }

  // Reads the escape at at_ (after its backslash) if it is one character,
  // the same inside and outside a class.
  uint32_t EscapedChar(bool in_class) {
    const char16_t c = in_[at_++];
    switch (c) {
      case 'f':
        return '\f';
      case 'n':
        return '\n';
      case 'r':
        return '\r';
      case 't':
        return '\t';
      case 'v':
        return '\v';
      case 'x':
        if (const auto value = Hex(at_, 2)) {
          at_ += 2;
          return *value;
        }
        return c;
      case 'u':
        if (const auto value = Hex(at_, 4)) {
          at_ += 4;
          return *value;
        }
        return c;
      case 'c':
        if (at_ < in_.size() &&
            (IsLetter(in_[at_]) ||
             (in_class && (IsDigit(in_[at_]) || in_[at_] == '_')))) {
          return in_[at_++] % 32;
        }
        --at_;  // the backslash is itself
        return '\\';
      default:
        break;
    }
    if (IsOctal(c)) {
      uint32_t value = c - '0';
      const int more = c <= '3' ? 2 : 1;
      for (int i = 0; i < more && at_ < in_.size() && IsOctal(in_[at_]); ++i) {
        value = value * 8 + (in_[at_++] - '0');
      }
      return value;
    }
    return c;
  }

  // The class an escape stands for (\d, \W, ...).
  static std::optional<CharSet> EscapedClass(char16_t c) {
    switch (c) {
      case 'd':
        return kDigits;
      case 'D':
        return Complement(kDigits);
      case 'w':
        return kWord;
      case 'W':
        return Complement(kWord);
      case 's':
        return kSpace;
      case 'S':
        return Complement(kSpace);
      default:
        return std::nullopt;
    }
  }

  void Escape() {
    ++at_;
    if (at_ >= in_.size()) return Fail();
    const char16_t c = in_[at_];
    if (c == 'b' || c == 'B') {
      Emit(c == 'b' ? "\\b" : "\\B");
      ++at_;
      return Quantifier(Repeatable::kNo);
    }
    if (const auto set = EscapedClass(c)) {
      EmitSet(*set);
      ++at_;
    } else if (c == 'k' && !names_.empty()) {
      const size_t end = in_.find(u'>', at_);
      if (!At(at_ + 1, '<') || end == std::u16string_view::npos) return Fail();
      const auto it =
          names_.find(std::u16string(in_.substr(at_ + 2, end - at_ - 2)));
      if (it == names_.end()) return Fail();
      Emit(absl::StrFormat("\\g{%d}", it->second));
      at_ = end + 1;
    } else if (IsDigit(c) && c != '0' && Reference()) {
      // written by Reference
    } else {
      EmitChar(EscapedChar(/*in_class=*/false));
    }
    Quantifier(Repeatable::kYes);
  }

  // A \1 is a reference if there are that many groups; otherwise it is an old
  // octal escape.
  bool Reference() {
    size_t end = at_;
    int number = 0;
    while (end < in_.size() && IsDigit(in_[end]) && number < 100000) {
      number = number * 10 + (in_[end++] - '0');
    }
    if (number > group_count_) return false;
    Emit(absl::StrFormat("\\g{%d}", number));
    at_ = end;
    return true;
  }

  // One member of a class: a character, or a set (\d).
  struct ClassAtom {
    std::optional<uint32_t> character;
    CharSet set;
  };

  ClassAtom ReadClassAtom() {
    if (in_[at_] != '\\') return {in_[at_++], {}};
    ++at_;
    if (at_ >= in_.size()) {
      Fail();
      return {0, {}};
    }
    if (const auto set = EscapedClass(in_[at_])) {
      ++at_;
      return {std::nullopt, *set};
    }
    if (in_[at_] == 'b') {
      ++at_;
      return {'\b', {}};
    }
    return {EscapedChar(/*in_class=*/true), {}};
  }

  void Class() {
    ++at_;
    const bool negated = At(at_, '^');
    if (negated) ++at_;
    CharSet set;
    const auto add = [&set](const ClassAtom& atom) {
      if (atom.character) {
        set.emplace_back(*atom.character, *atom.character);
      } else {
        set.insert(set.end(), atom.set.begin(), atom.set.end());
      }
    };
    while (valid_) {
      if (at_ >= in_.size()) return Fail();
      if (in_[at_] == ']') break;
      const ClassAtom first = ReadClassAtom();
      if (!At(at_, '-') || At(at_ + 1, ']') || at_ + 1 >= in_.size()) {
        add(first);
        continue;
      }
      ++at_;
      const ClassAtom last = ReadClassAtom();
      if (first.character && last.character) {
        if (*first.character > *last.character) return Fail();
        set.emplace_back(*first.character, *last.character);
      } else {  // [\w-.]: the hyphen is itself
        add(first);
        add(last);
        set.emplace_back('-', '-');
      }
    }
    ++at_;
    EmitSet(negated ? Complement(set) : set);
    Quantifier(Repeatable::kYes);
  }

  std::u16string_view in_;
  std::u16string out_;
  size_t at_ = 0;
  bool valid_ = true;
  int group_count_ = 0;
  std::map<std::u16string, int> names_;
  std::vector<Repeatable> groups_;
};

PCRE2_SPTR Units(std::u16string_view text) {
  static_assert(sizeof(PCRE2_UCHAR) == sizeof(char16_t));
  return reinterpret_cast<PCRE2_SPTR>(text.data());
}

struct MatchDataDeleter {
  void operator()(pcre2_match_data* data) const { pcre2_match_data_free(data); }
};
using MatchData = std::unique_ptr<pcre2_match_data, MatchDataDeleter>;

}  // namespace

struct Regex::Code {
  pcre2_code* code = nullptr;
  pcre2_match_context* context = nullptr;
  Code() = default;
  Code(const Code&) = delete;
  Code& operator=(const Code&) = delete;
  ~Code() {
    pcre2_match_context_free(context);
    pcre2_code_free(code);
  }

  // Matches from `start`: the ends of each group, or empty for no match.
  std::vector<std::pair<size_t, size_t>> Execute(std::u16string_view text,
                                                 size_t start) const {
    const MatchData data(pcre2_match_data_create_from_pattern(code, nullptr));
    if (data == nullptr) return {};
    const int count = pcre2_match(code, Units(text), text.size(), start, 0,
                                  data.get(), context);
    if (count < 0) return {};
    const PCRE2_SIZE* ends = pcre2_get_ovector_pointer(data.get());
    std::vector<std::pair<size_t, size_t>> groups;
    for (uint32_t i = 0; i < pcre2_get_ovector_count(data.get()); ++i) {
      groups.emplace_back(ends[2 * i], ends[2 * i + 1]);
    }
    return groups;
  }
};

std::shared_ptr<const Regex> Regex::Compile(std::u16string_view pattern) {
  int error = 0;
  PCRE2_SIZE offset = 0;
  auto code = std::make_shared<Code>();
  code->code = pcre2_compile(
      Units(pattern), pattern.size(),
      PCRE2_DOLLAR_ENDONLY | PCRE2_MATCH_UNSET_BACKREF | PCRE2_NEVER_UTF,
      &error, &offset, nullptr);
  code->context = pcre2_match_context_create(nullptr);
  if (code->code == nullptr || code->context == nullptr) return nullptr;
  // Enough for any reasonable search, and tens of milliseconds at most.
  pcre2_set_match_limit(code->context, 1'000'000);
  return std::shared_ptr<const Regex>(new Regex(std::move(code)));
}

std::shared_ptr<const Regex> Regex::CompileJs(std::string_view pattern) {
  const auto translated = TranslateJsRegex(Utf8ToUtf16(pattern));
  return translated ? Compile(*translated) : nullptr;
}

bool Regex::Search(std::string_view text) const {
  return !code_->Execute(Utf8ToUtf16(text), 0).empty();
}

namespace {

Regex::Groups GroupTexts(std::u16string_view text,
                         const std::vector<std::pair<size_t, size_t>>& ends) {
  Regex::Groups groups;
  for (const auto& [from, to] : ends) {
    groups.push_back(from == PCRE2_UNSET || to < from
                         ? ""
                         : Utf16ToUtf8(text.substr(from, to - from)));
  }
  return groups;
}

}  // namespace

std::optional<Regex::Groups> Regex::Match(std::string_view text) const {
  const std::u16string units = Utf8ToUtf16(text);
  const auto ends = code_->Execute(units, 0);
  if (ends.empty()) return std::nullopt;
  return GroupTexts(units, ends);
}

std::string Regex::ReplaceAll(
    std::string_view text,
    const std::function<std::string(const Groups&)>& replacement,
    bool only_first) const {
  const std::u16string units = Utf8ToUtf16(text);
  const std::u16string_view view = units;
  std::string result;
  size_t copied = 0;
  size_t start = 0;
  while (start <= view.size()) {
    const auto ends = code_->Execute(view, start);
    if (ends.empty()) break;
    const auto [from, to] = ends[0];
    result += Utf16ToUtf8(view.substr(copied, from - copied));
    result += replacement(GroupTexts(view, ends));
    copied = to;
    start = to > from ? to : to + 1;
    if (only_first) break;
  }
  return result + Utf16ToUtf8(view.substr(std::min(copied, view.size())));
}

std::optional<std::u16string> TranslateJsRegex(std::u16string_view pattern) {
  return Translator(pattern).Run();
}

}  // namespace featurehub::internal
