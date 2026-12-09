#include "ddb/sql.hpp"

#include <cctype>
#include <stdexcept>

namespace ddb {
namespace {

struct Lexer {
    std::vector<std::string> toks;
    size_t pos = 0;
    explicit Lexer(const std::string& s) {
        size_t i = 0;
        while (i < s.size()) {
            unsigned char c = s[i];
            if (std::isspace(c) || c == ';') { ++i; continue; }
            if (std::isalpha(c) || c == '_') {
                size_t j = i;
                while (j < s.size() && (std::isalnum(static_cast<unsigned char>(s[j])) || s[j] == '_')) ++j;
                toks.push_back(s.substr(i, j - i)); i = j;
            } else if (std::isdigit(c) || (c == '-' && i + 1 < s.size() && std::isdigit(static_cast<unsigned char>(s[i + 1])))) {
                size_t j = i + 1;
                while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) ++j;
                toks.push_back(s.substr(i, j - i)); i = j;
            } else if ((c == '<' || c == '>' || c == '!') && i + 1 < s.size() && (s[i + 1] == '=' || (c == '<' && s[i + 1] == '>'))) {
                toks.push_back(s.substr(i, 2)); i += 2;
            } else if (std::string("(),*=<>.").find(static_cast<char>(c)) != std::string::npos) {
                toks.push_back(std::string(1, static_cast<char>(c))); ++i;
            } else {
                throw std::runtime_error(std::string("unexpected character '") + static_cast<char>(c) + "'");
            }
        }
    }
    static std::string upper(std::string s) {
        for (auto& ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        return s;
    }
    bool done() const { return pos >= toks.size(); }
    std::string peek(size_t k = 0) const { return pos + k < toks.size() ? toks[pos + k] : ""; }
    std::string next() {
        if (done()) throw std::runtime_error("unexpected end of statement");
        return toks[pos++];
    }
    bool accept(const std::string& kw) {
        if (!done() && upper(toks[pos]) == kw) { ++pos; return true; }
        return false;
    }
    void expect(const std::string& kw) {
        if (!accept(kw)) throw std::runtime_error("expected " + kw + " near '" + peek() + "'");
    }
    std::string ident() {
        auto t = next();
        if (!(std::isalpha(static_cast<unsigned char>(t[0])) || t[0] == '_')) throw std::runtime_error("expected identifier, got " + t);
        return t;
    }
    int64_t number() {
        auto t = next();
        size_t used = 0;
        int64_t v = 0;
        try { v = std::stoll(t, &used); } catch (const std::exception&) { used = 0; }
        if (used != t.size()) throw std::runtime_error("expected integer, got " + t);
        return v;
    }
    ColumnRef column() {
        ColumnRef r{"", ident()};
        if (accept(".")) { r.table = r.column; r.column = ident(); }
        return r;
    }
};

Op to_op(const std::string& t) {
    if (t == "=") return Op::Eq;
    if (t == "!=" || t == "<>") return Op::Ne;
    if (t == "<") return Op::Lt;
    if (t == "<=") return Op::Le;
    if (t == ">") return Op::Gt;
    if (t == ">=") return Op::Ge;
    throw std::runtime_error("unknown operator " + t);
}

Select parse_select(Lexer& lx) {
    Select q;
    do {
        SelectItem it;
        const auto head = Lexer::upper(lx.peek());
        if (lx.accept("*")) {
            it.star = true;
        } else if (lx.peek(1) == "(") {
            lx.next();
            lx.expect("(");
            if (head == "COUNT") { it.agg = Agg::Count; lx.expect("*"); }
            else {
                if (head == "SUM") it.agg = Agg::Sum;
                else if (head == "MIN") it.agg = Agg::Min;
                else if (head == "MAX") it.agg = Agg::Max;
                else throw std::runtime_error("unknown aggregate " + head);
                it.col = lx.column();
            }
            lx.expect(")");
        } else {
            it.col = lx.column();
        }
        q.items.push_back(it);
    } while (lx.accept(","));
    lx.expect("FROM");
    q.tables.push_back(lx.ident());
    while (lx.accept("JOIN")) {
        q.tables.push_back(lx.ident());
        lx.expect("ON");
        JoinCond j;
        j.left = lx.column();
        lx.expect("=");
        j.right = lx.column();
        q.joins.push_back(j);
    }
    if (lx.accept("WHERE")) {
        do {
            Predicate p{lx.column(), Op::Eq, 0};
            p.op = to_op(lx.next());
            p.value = lx.number();
            q.where.push_back(p);
        } while (lx.accept("AND"));
    }
    if (lx.accept("GROUP")) { lx.expect("BY"); q.group_by = lx.column(); }
    if (lx.accept("LIMIT")) {
        const auto n = lx.number();
        if (n < 0) throw std::runtime_error("LIMIT must be non-negative");
        q.limit = static_cast<uint64_t>(n);
    }
    return q;
}

}  // namespace

const char* op_name(Op op) {
    switch (op) {
        case Op::Eq: return "=";
        case Op::Ne: return "!=";
        case Op::Lt: return "<";
        case Op::Le: return "<=";
        case Op::Gt: return ">";
        case Op::Ge: return ">=";
    }
    return "?";
}

Statement parse(const std::string& sql) {
    Lexer lx(sql);
    Statement st;
    if (lx.accept("SELECT")) {
        st.select = parse_select(lx);
    } else if (lx.accept("INSERT")) {
        lx.expect("INTO");
        Insert ins;
        ins.table = lx.ident();
        lx.expect("VALUES");
        lx.expect("(");
        do ins.values.push_back(lx.number()); while (lx.accept(","));
        lx.expect(")");
        st.insert = ins;
    } else {
        throw std::runtime_error("only SELECT and INSERT are supported");
    }
    if (!lx.done()) throw std::runtime_error("trailing input near '" + lx.peek() + "'");
    return st;
}

}  // namespace ddb
