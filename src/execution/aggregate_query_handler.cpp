#include "execution/aggregate_query_handler.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "errors.h"
#include "execution/execution_defs.h"
#include "record/rm_scan.h"
#include "record_printer.h"

namespace {

std::string trim(const std::string &input) {
    size_t begin = 0;
    while (begin < input.size() && std::isspace(static_cast<unsigned char>(input[begin]))) {
        begin++;
    }
    size_t end = input.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(input[end - 1]))) {
        end--;
    }
    return input.substr(begin, end - begin);
}

std::string upper(std::string input) {
    std::transform(input.begin(), input.end(), input.begin(), [](unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });
    return input;
}

bool starts_with_keyword(const std::string &sql, const std::string &keyword) {
    std::string trimmed = trim(sql);
    if (trimmed.size() < keyword.size()) {
        return false;
    }
    return upper(trimmed.substr(0, keyword.size())) == upper(keyword);
}

bool is_identifier_start(char ch) {
    return std::isalpha(static_cast<unsigned char>(ch)) || ch == '_';
}

bool is_identifier_char(char ch) {
    return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_';
}

std::optional<size_t> find_keyword_outside_quotes(const std::string &sql, const std::string &keyword) {
    std::string target = upper(keyword);
    bool in_string = false;
    for (size_t i = 0; i + target.size() <= sql.size(); ++i) {
        if (sql[i] == '\'') {
            in_string = !in_string;
            continue;
        }
        if (in_string) {
            continue;
        }
        if (upper(sql.substr(i, target.size())) == target) {
            return i;
        }
    }
    return std::nullopt;
}

enum class AggType { Count, Max, Min, Sum, Avg };

struct ScalarValue {
    ColType type = TYPE_INT;
    int int_val = 0;
    float float_val = 0;
    std::string str_val;

    static ScalarValue from_int(int value) {
        ScalarValue result;
        result.type = TYPE_INT;
        result.int_val = value;
        return result;
    }

    static ScalarValue from_float(float value) {
        ScalarValue result;
        result.type = TYPE_FLOAT;
        result.float_val = value;
        return result;
    }

    static ScalarValue from_string(std::string value) {
        ScalarValue result;
        result.type = TYPE_STRING;
        result.str_val = std::move(value);
        return result;
    }
};

int compare_scalar_values(const ScalarValue &lhs, const ScalarValue &rhs) {
    if (lhs.type == TYPE_STRING || rhs.type == TYPE_STRING) {
        if (lhs.type != rhs.type) {
            throw IncompatibleTypeError(coltype2str(lhs.type), coltype2str(rhs.type));
        }
        return (lhs.str_val > rhs.str_val) - (lhs.str_val < rhs.str_val);
    }
    if (lhs.type == TYPE_FLOAT || rhs.type == TYPE_FLOAT) {
        float left = (lhs.type == TYPE_FLOAT) ? lhs.float_val : static_cast<float>(lhs.int_val);
        float right = (rhs.type == TYPE_FLOAT) ? rhs.float_val : static_cast<float>(rhs.int_val);
        return (left > right) - (left < right);
    }
    return (lhs.int_val > rhs.int_val) - (lhs.int_val < rhs.int_val);
}

bool compare_result_with_op(int cmp, const std::string &op) {
    if (op == "=") {
        return cmp == 0;
    }
    if (op == "<>" || op == "!=") {
        return cmp != 0;
    }
    if (op == "<") {
        return cmp < 0;
    }
    if (op == ">") {
        return cmp > 0;
    }
    if (op == "<=") {
        return cmp <= 0;
    }
    if (op == ">=") {
        return cmp >= 0;
    }
    throw RMDBError("Unsupported comparison operator: " + op);
}

std::string scalar_to_key(const ScalarValue &value) {
    switch (value.type) {
        case TYPE_INT:
            return "I:" + std::to_string(value.int_val);
        case TYPE_FLOAT: {
            std::ostringstream oss;
            oss << std::setprecision(9) << value.float_val;
            return "F:" + oss.str();
        }
        case TYPE_STRING:
            return "S:" + value.str_val;
    }
    return "";
}

std::string scalar_to_string(const ScalarValue &value) {
    switch (value.type) {
        case TYPE_INT:
            return std::to_string(value.int_val);
        case TYPE_FLOAT:
            return std::to_string(value.float_val);
        case TYPE_STRING:
            return value.str_val;
    }
    return "";
}

ScalarValue read_scalar_from_record(const ColMeta &col, const RmRecord &record) {
    const char *data = record.data + col.offset;
    if (col.type == TYPE_INT) {
        return ScalarValue::from_int(*reinterpret_cast<const int *>(data));
    }
    if (col.type == TYPE_FLOAT) {
        return ScalarValue::from_float(*reinterpret_cast<const float *>(data));
    }
    std::string value(data, col.len);
    value.resize(strlen(value.c_str()));
    return ScalarValue::from_string(value);
}

struct Token {
    enum class Type {
        Identifier,
        Number,
        String,
        Comma,
        Dot,
        Star,
        LParen,
        RParen,
        Semicolon,
        Operator,
        End,
    };

    Type type;
    std::string text;
};

class TokenStream {
   public:
    explicit TokenStream(const std::string &sql) : tokens_(tokenize(sql)) {}

    const Token &peek(size_t offset = 0) const {
        size_t index = pos_ + offset;
        if (index >= tokens_.size()) {
            return tokens_.back();
        }
        return tokens_[index];
    }

    Token consume() {
        if (pos_ >= tokens_.size()) {
            return tokens_.back();
        }
        return tokens_[pos_++];
    }

    bool try_consume(Token::Type type, const std::string &text = "") {
        if (peek().type != type) {
            return false;
        }
        if (!text.empty() && upper(peek().text) != upper(text)) {
            return false;
        }
        consume();
        return true;
    }

    bool try_consume_keyword(const std::string &keyword) {
        return try_consume(Token::Type::Identifier, keyword);
    }

    Token expect(Token::Type type, const std::string &message) {
        if (peek().type != type) {
            throw RMDBError(message);
        }
        return consume();
    }

    Token expect_keyword(const std::string &keyword, const std::string &message) {
        if (peek().type != Token::Type::Identifier || upper(peek().text) != upper(keyword)) {
            throw RMDBError(message);
        }
        return consume();
    }

   private:
    std::vector<Token> tokens_;
    size_t pos_ = 0;

    static std::vector<Token> tokenize(const std::string &sql) {
        std::vector<Token> tokens;
        for (size_t i = 0; i < sql.size();) {
            char ch = sql[i];
            if (std::isspace(static_cast<unsigned char>(ch))) {
                i++;
                continue;
            }
            if (is_identifier_start(ch)) {
                size_t begin = i++;
                while (i < sql.size() && is_identifier_char(sql[i])) {
                    i++;
                }
                tokens.push_back({Token::Type::Identifier, sql.substr(begin, i - begin)});
                continue;
            }
            if (std::isdigit(static_cast<unsigned char>(ch)) ||
                (ch == '-' && i + 1 < sql.size() && std::isdigit(static_cast<unsigned char>(sql[i + 1])))) {
                size_t begin = i++;
                bool seen_dot = false;
                while (i < sql.size()) {
                    if (std::isdigit(static_cast<unsigned char>(sql[i]))) {
                        i++;
                        continue;
                    }
                    if (sql[i] == '.' && !seen_dot) {
                        seen_dot = true;
                        i++;
                        continue;
                    }
                    break;
                }
                tokens.push_back({Token::Type::Number, sql.substr(begin, i - begin)});
                continue;
            }
            if (ch == '\'') {
                size_t begin = i++;
                while (i < sql.size()) {
                    if (sql[i] == '\'') {
                        i++;
                        if (i < sql.size() && sql[i] == '\'') {
                            i++;
                            continue;
                        }
                        break;
                    }
                    i++;
                }
                if (i > sql.size() || sql[i - 1] != '\'') {
                    throw RMDBError("Unterminated string literal");
                }
                tokens.push_back({Token::Type::String, sql.substr(begin, i - begin)});
                continue;
            }
            if (ch == ',' || ch == '.' || ch == '*' || ch == '(' || ch == ')' || ch == ';') {
                Token::Type type = Token::Type::Comma;
                switch (ch) {
                    case ',':
                        type = Token::Type::Comma;
                        break;
                    case '.':
                        type = Token::Type::Dot;
                        break;
                    case '*':
                        type = Token::Type::Star;
                        break;
                    case '(':
                        type = Token::Type::LParen;
                        break;
                    case ')':
                        type = Token::Type::RParen;
                        break;
                    default:
                        type = Token::Type::Semicolon;
                        break;
                }
                tokens.push_back({type, std::string(1, ch)});
                i++;
                continue;
            }
            if (ch == '<' || ch == '>' || ch == '=' || ch == '!') {
                std::string op(1, ch);
                if (i + 1 < sql.size()) {
                    char next = sql[i + 1];
                    if ((ch == '<' && (next == '=' || next == '>')) || (ch == '>' && next == '=') ||
                        (ch == '!' && next == '=')) {
                        op.push_back(next);
                        i++;
                    }
                }
                tokens.push_back({Token::Type::Operator, op});
                i++;
                continue;
            }
            throw RMDBError("Unsupported token in aggregate query: " + std::string(1, ch));
        }
        tokens.push_back({Token::Type::End, ""});
        return tokens;
    }
};

struct RawColumnRef {
    std::string table_name;
    std::string col_name;
};

struct RawAggRef {
    AggType type;
    bool star = false;
    RawColumnRef column;
};

enum class RawOperandKind { Column, Literal, Aggregate };

struct RawOperand {
    RawOperandKind kind = RawOperandKind::Column;
    RawColumnRef column;
    ScalarValue literal;
    RawAggRef aggregate;
};

struct RawCondition {
    RawOperand lhs;
    std::string op;
    RawOperand rhs;
};

struct RawSelectItem {
    bool select_all = false;
    bool is_aggregate = false;
    RawColumnRef column;
    RawAggRef aggregate;
    std::string alias;
};

struct OrderItem {
    std::string name;
    bool desc = false;
};

struct ParsedQuery {
    std::vector<RawSelectItem> select_items;
    std::string table_name;
    std::vector<RawCondition> where_conditions;
    std::vector<RawColumnRef> group_by_columns;
    std::vector<RawCondition> having_conditions;
    std::vector<OrderItem> order_by_items;
    std::optional<int> limit;
};

struct ResolvedColumn {
    ColMeta meta;
};

struct AggRef {
    AggType type;
    bool star = false;
    ResolvedColumn column;
    std::string key;
    std::string default_header;
};

enum class OperandKind { Column, Literal, Aggregate };

struct Operand {
    OperandKind kind = OperandKind::Column;
    ResolvedColumn column;
    ScalarValue literal;
    AggRef aggregate;
};

struct Condition {
    Operand lhs;
    std::string op;
    Operand rhs;
};

struct SelectItem {
    bool select_all = false;
    bool is_aggregate = false;
    ResolvedColumn column;
    AggRef aggregate;
    std::string header;
};

struct QueryPlan {
    std::string table_name;
    std::vector<SelectItem> select_items;
    std::vector<Condition> where_conditions;
    std::vector<ResolvedColumn> group_by_columns;
    std::vector<Condition> having_conditions;
    std::vector<OrderItem> order_by_items;
    std::optional<int> limit;
    bool has_aggregate = false;
    bool has_group_by = false;
    std::vector<AggRef> aggregate_refs;
    std::unordered_map<std::string, ResolvedColumn> columns_by_name;
};

AggType parse_agg_type(const std::string &name) {
    std::string keyword = upper(name);
    if (keyword == "COUNT") {
        return AggType::Count;
    }
    if (keyword == "MAX") {
        return AggType::Max;
    }
    if (keyword == "MIN") {
        return AggType::Min;
    }
    if (keyword == "SUM") {
        return AggType::Sum;
    }
    if (keyword == "AVG") {
        return AggType::Avg;
    }
    throw RMDBError("Unsupported aggregate function: " + name);
}

std::string agg_name(AggType type) {
    switch (type) {
        case AggType::Count:
            return "COUNT";
        case AggType::Max:
            return "MAX";
        case AggType::Min:
            return "MIN";
        case AggType::Sum:
            return "SUM";
        case AggType::Avg:
            return "AVG";
    }
    return "";
}

class AggregateSqlParser {
   public:
    ParsedQuery parse(const std::string &sql) const {
        TokenStream ts(sql);
        ParsedQuery query;
        ts.expect_keyword("SELECT", "SELECT expected");
        query.select_items = parse_select_items(ts);
        ts.expect_keyword("FROM", "FROM expected");
        query.table_name = ts.expect(Token::Type::Identifier, "Table name expected after FROM").text;

        if (ts.try_consume_keyword("WHERE")) {
            query.where_conditions = parse_conditions(ts, false);
        }
        if (ts.try_consume_keyword("GROUP")) {
            ts.expect_keyword("BY", "BY expected after GROUP");
            query.group_by_columns = parse_group_by(ts);
        }
        if (ts.try_consume_keyword("HAVING")) {
            query.having_conditions = parse_conditions(ts, true);
        }
        if (ts.try_consume_keyword("ORDER")) {
            ts.expect_keyword("BY", "BY expected after ORDER");
            query.order_by_items = parse_order_by(ts);
        }
        if (ts.try_consume_keyword("LIMIT")) {
            auto token = ts.expect(Token::Type::Number, "LIMIT value must be an integer");
            query.limit = std::stoi(token.text);
        }
        ts.try_consume(Token::Type::Semicolon);
        if (ts.peek().type != Token::Type::End) {
            throw RMDBError("Unexpected token after aggregate query: " + ts.peek().text);
        }
        return query;
    }

   private:
    static RawColumnRef parse_column_ref(TokenStream &ts) {
        auto first = ts.expect(Token::Type::Identifier, "Column name expected");
        if (ts.try_consume(Token::Type::Dot)) {
            auto second = ts.expect(Token::Type::Identifier, "Column name expected after '.'");
            return {first.text, second.text};
        }
        return {"", first.text};
    }

    static RawAggRef parse_aggregate(TokenStream &ts) {
        auto func = ts.expect(Token::Type::Identifier, "Aggregate function expected");
        RawAggRef agg;
        agg.type = parse_agg_type(func.text);
        ts.expect(Token::Type::LParen, "'(' expected after aggregate function");
        if (ts.try_consume(Token::Type::Star)) {
            agg.star = true;
        } else {
            agg.column = parse_column_ref(ts);
        }
        ts.expect(Token::Type::RParen, "')' expected after aggregate argument");
        return agg;
    }

    static bool is_clause_keyword(const Token &token) {
        if (token.type != Token::Type::Identifier) {
            return false;
        }
        std::string keyword = upper(token.text);
        return keyword == "FROM" || keyword == "WHERE" || keyword == "GROUP" || keyword == "HAVING" ||
               keyword == "ORDER" || keyword == "LIMIT" || keyword == "ASC" || keyword == "DESC" ||
               keyword == "AND";
    }

    static std::string parse_optional_alias(TokenStream &ts) {
        if (ts.try_consume_keyword("AS")) {
            return ts.expect(Token::Type::Identifier, "Alias expected after AS").text;
        }
        if (ts.peek().type == Token::Type::Identifier && !is_clause_keyword(ts.peek())) {
            return ts.consume().text;
        }
        return "";
    }

    static std::vector<RawSelectItem> parse_select_items(TokenStream &ts) {
        std::vector<RawSelectItem> items;
        while (true) {
            RawSelectItem item;
            if (ts.try_consume(Token::Type::Star)) {
                item.select_all = true;
            } else if (ts.peek().type == Token::Type::Identifier &&
                       (upper(ts.peek().text) == "COUNT" || upper(ts.peek().text) == "MAX" ||
                        upper(ts.peek().text) == "MIN" || upper(ts.peek().text) == "SUM" ||
                        upper(ts.peek().text) == "AVG") &&
                       ts.peek(1).type == Token::Type::LParen) {
                item.is_aggregate = true;
                item.aggregate = parse_aggregate(ts);
            } else {
                item.column = parse_column_ref(ts);
            }
            item.alias = parse_optional_alias(ts);
            items.push_back(item);
            if (!ts.try_consume(Token::Type::Comma)) {
                break;
            }
        }
        return items;
    }

    static ScalarValue parse_literal(const Token &token) {
        if (token.type == Token::Type::Number) {
            if (token.text.find('.') != std::string::npos) {
                return ScalarValue::from_float(std::stof(token.text));
            }
            return ScalarValue::from_int(std::stoi(token.text));
        }
        if (token.type == Token::Type::String) {
            return ScalarValue::from_string(token.text.substr(1, token.text.size() - 2));
        }
        throw RMDBError("Literal expected");
    }

    static RawOperand parse_operand(TokenStream &ts, bool allow_aggregate) {
        RawOperand operand;
        bool aggregate_like = ts.peek().type == Token::Type::Identifier &&
                              (upper(ts.peek().text) == "COUNT" || upper(ts.peek().text) == "MAX" ||
                               upper(ts.peek().text) == "MIN" || upper(ts.peek().text) == "SUM" ||
                               upper(ts.peek().text) == "AVG") &&
                              ts.peek(1).type == Token::Type::LParen;
        if (aggregate_like) {
            if (!allow_aggregate) {
                throw RMDBError("Aggregate functions are not allowed in WHERE");
            }
            operand.kind = RawOperandKind::Aggregate;
            operand.aggregate = parse_aggregate(ts);
            return operand;
        }
        if (ts.peek().type == Token::Type::Identifier) {
            operand.kind = RawOperandKind::Column;
            operand.column = parse_column_ref(ts);
            return operand;
        }
        if (ts.peek().type == Token::Type::Number || ts.peek().type == Token::Type::String) {
            operand.kind = RawOperandKind::Literal;
            operand.literal = parse_literal(ts.consume());
            return operand;
        }
        throw RMDBError("Operand expected");
    }

    static std::vector<RawCondition> parse_conditions(TokenStream &ts, bool allow_aggregate) {
        std::vector<RawCondition> conditions;
        while (true) {
            RawCondition condition;
            condition.lhs = parse_operand(ts, allow_aggregate);
            condition.op = ts.expect(Token::Type::Operator, "Comparison operator expected").text;
            condition.rhs = parse_operand(ts, allow_aggregate);
            conditions.push_back(condition);
            if (!ts.try_consume_keyword("AND")) {
                break;
            }
        }
        return conditions;
    }

    static std::vector<RawColumnRef> parse_group_by(TokenStream &ts) {
        std::vector<RawColumnRef> columns;
        while (true) {
            columns.push_back(parse_column_ref(ts));
            if (!ts.try_consume(Token::Type::Comma)) {
                break;
            }
        }
        return columns;
    }

    static std::vector<OrderItem> parse_order_by(TokenStream &ts) {
        std::vector<OrderItem> items;
        while (true) {
            auto column = parse_column_ref(ts);
            std::string name = column.col_name;
            if (!column.table_name.empty()) {
                name = column.table_name + "." + column.col_name;
            }
            bool desc = false;
            if (ts.try_consume_keyword("ASC")) {
                desc = false;
            } else if (ts.try_consume_keyword("DESC")) {
                desc = true;
            }
            items.push_back({name, desc});
            if (!ts.try_consume(Token::Type::Comma)) {
                break;
            }
        }
        return items;
    }
};

ResolvedColumn resolve_column_ref(const RawColumnRef &column, const QueryPlan &query, const TabMeta &tab) {
    std::string col_name = column.col_name;
    if (column.table_name.empty()) {
        auto it = query.columns_by_name.find(col_name);
        if (it == query.columns_by_name.end()) {
            throw ColumnNotFoundError(col_name);
        }
        return {it->second.meta};
    }
    if (column.table_name != tab.name) {
        throw ColumnNotFoundError(column.table_name + "." + col_name);
    }
    auto it = query.columns_by_name.find(col_name);
    if (it == query.columns_by_name.end()) {
        throw ColumnNotFoundError(col_name);
    }
    return {it->second.meta};
}

std::string default_header(const AggRef &agg) {
    if (agg.star) {
        return agg_name(agg.type) + "(*)";
    }
    return agg_name(agg.type) + "(" + agg.column.meta.name + ")";
}

AggRef resolve_aggregate(const RawAggRef &raw, const QueryPlan &query, const TabMeta &tab) {
    AggRef agg;
    agg.type = raw.type;
    agg.star = raw.star;
    if (!raw.star) {
        agg.column = resolve_column_ref(raw.column, query, tab);
    }
    if (raw.type != AggType::Count) {
        ColType type = agg.column.meta.type;
        if (type == TYPE_STRING) {
            throw RMDBError(agg_name(raw.type) + " only supports int or float columns");
        }
    }
    agg.key = agg.star ? (agg_name(raw.type) + "(*)") : (agg_name(raw.type) + "(" + agg.column.meta.name + ")");
    agg.default_header = default_header(agg);
    return agg;
}

Operand resolve_operand(const RawOperand &raw, const QueryPlan &query, const TabMeta &tab, bool allow_aggregate) {
    Operand operand;
    if (raw.kind == RawOperandKind::Literal) {
        operand.kind = OperandKind::Literal;
        operand.literal = raw.literal;
        return operand;
    }
    if (raw.kind == RawOperandKind::Column) {
        operand.kind = OperandKind::Column;
        operand.column = resolve_column_ref(raw.column, query, tab);
        return operand;
    }
    if (!allow_aggregate) {
        throw RMDBError("Aggregate functions are not allowed in WHERE");
    }
    operand.kind = OperandKind::Aggregate;
    operand.aggregate = resolve_aggregate(raw.aggregate, query, tab);
    return operand;
}

Condition resolve_condition(const RawCondition &raw,
                            const QueryPlan &query,
                            const TabMeta &tab,
                            bool allow_aggregate) {
    Condition condition;
    condition.lhs = resolve_operand(raw.lhs, query, tab, allow_aggregate);
    condition.op = raw.op;
    condition.rhs = resolve_operand(raw.rhs, query, tab, allow_aggregate);
    return condition;
}

struct AggAccumulator {
    AggType type;
    ColType input_type = TYPE_INT;
    bool initialized = false;
    int count = 0;
    long double numeric_sum = 0;
    ScalarValue best;

    void add(const std::optional<ScalarValue> &value) {
        if (type == AggType::Count) {
            count++;
            return;
        }
        if (!value.has_value()) {
            return;
        }
        const ScalarValue &scalar = *value;
        if (!initialized) {
            best = scalar;
            initialized = true;
        }
        switch (type) {
            case AggType::Max:
                if (compare_scalar_values(scalar, best) > 0) {
                    best = scalar;
                }
                break;
            case AggType::Min:
                if (compare_scalar_values(scalar, best) < 0) {
                    best = scalar;
                }
                break;
            case AggType::Sum:
            case AggType::Avg:
                if (input_type == TYPE_FLOAT) {
                    numeric_sum += scalar.float_val;
                } else {
                    numeric_sum += scalar.int_val;
                }
                count++;
                break;
            case AggType::Count:
                break;
        }
    }

    ScalarValue result() const {
        switch (type) {
            case AggType::Count:
                return ScalarValue::from_int(count);
            case AggType::Max:
            case AggType::Min:
                if (!initialized) {
                    return input_type == TYPE_FLOAT ? ScalarValue::from_float(0) : ScalarValue::from_int(0);
                }
                return best;
            case AggType::Sum:
                if (input_type == TYPE_FLOAT) {
                    return ScalarValue::from_float(static_cast<float>(numeric_sum));
                }
                return ScalarValue::from_int(static_cast<int>(numeric_sum));
            case AggType::Avg:
                if (count == 0) {
                    return ScalarValue::from_float(0);
                }
                return ScalarValue::from_float(static_cast<float>(numeric_sum / count));
        }
        return ScalarValue::from_int(0);
    }
};

struct GroupState {
    std::vector<ScalarValue> group_values;
    std::unordered_map<std::string, AggAccumulator> aggs;
};

struct ResultRow {
    std::vector<ScalarValue> values;
    std::unordered_map<std::string, ScalarValue> lookup;
};

class AggregateQueryExecutor {
   public:
    explicit AggregateQueryExecutor(SmManager *sm_manager) : sm_manager_(sm_manager) {}

    QueryPlan build_plan(const std::string &sql) const {
        AggregateSqlParser parser;
        ParsedQuery parsed = parser.parse(sql);
        QueryPlan plan;
        plan.table_name = parsed.table_name;

        const TabMeta &tab = sm_manager_->db_.get_table(plan.table_name);
        for (const auto &col : tab.cols) {
            plan.columns_by_name[col.name] = ResolvedColumn{col};
        }

        for (const auto &raw_item : parsed.select_items) {
            if (raw_item.select_all) {
                if (parsed.select_items.size() != 1) {
                    throw RMDBError("'*' cannot be mixed with other select items");
                }
                if (!parsed.group_by_columns.empty()) {
                    throw RMDBError("'*' is not supported with GROUP BY");
                }
                for (const auto &col : tab.cols) {
                    SelectItem item;
                    item.column = ResolvedColumn{col};
                    item.header = col.name;
                    plan.select_items.push_back(item);
                }
                continue;
            }

            SelectItem item;
            item.is_aggregate = raw_item.is_aggregate;
            if (raw_item.is_aggregate) {
                item.aggregate = resolve_aggregate(raw_item.aggregate, plan, tab);
                item.header = raw_item.alias.empty() ? item.aggregate.default_header : raw_item.alias;
                plan.has_aggregate = true;
                register_aggregate(plan, item.aggregate);
            } else {
                item.column = resolve_column_ref(raw_item.column, plan, tab);
                item.header = raw_item.alias.empty() ? item.column.meta.name : raw_item.alias;
            }
            plan.select_items.push_back(item);
        }

        for (const auto &raw_cond : parsed.where_conditions) {
            plan.where_conditions.push_back(resolve_condition(raw_cond, plan, tab, false));
        }

        for (const auto &raw_group : parsed.group_by_columns) {
            plan.group_by_columns.push_back(resolve_column_ref(raw_group, plan, tab));
        }
        plan.has_group_by = !plan.group_by_columns.empty();

        for (const auto &raw_cond : parsed.having_conditions) {
            Condition condition = resolve_condition(raw_cond, plan, tab, true);
            plan.having_conditions.push_back(condition);
            if (condition.lhs.kind == OperandKind::Aggregate) {
                plan.has_aggregate = true;
                register_aggregate(plan, condition.lhs.aggregate);
            }
            if (condition.rhs.kind == OperandKind::Aggregate) {
                plan.has_aggregate = true;
                register_aggregate(plan, condition.rhs.aggregate);
            }
        }

        plan.order_by_items = parsed.order_by_items;
        plan.limit = parsed.limit;

        validate_semantics(plan);
        return plan;
    }

    void execute(const QueryPlan &plan, Context *context) const {
        std::vector<std::string> headers;
        headers.reserve(plan.select_items.size());
        for (const auto &item : plan.select_items) {
            headers.push_back(item.header);
        }

        auto rows = build_result_rows(plan);
        print_rows(headers, rows, context);
    }

   private:
    SmManager *sm_manager_;

    static void register_aggregate(QueryPlan &plan, const AggRef &agg) {
        for (const auto &existing : plan.aggregate_refs) {
            if (existing.key == agg.key) {
                return;
            }
        }
        plan.aggregate_refs.push_back(agg);
    }

    static bool column_in_group_by(const ResolvedColumn &column, const std::vector<ResolvedColumn> &group_by_columns) {
        return std::any_of(group_by_columns.begin(), group_by_columns.end(), [&](const auto &group_col) {
            return group_col.meta.name == column.meta.name;
        });
    }

    static void validate_semantics(const QueryPlan &plan) {
        if (plan.has_group_by) {
            for (const auto &item : plan.select_items) {
                if (!item.is_aggregate && !column_in_group_by(item.column, plan.group_by_columns)) {
                    throw RMDBError("Non-aggregate select columns must appear in GROUP BY");
                }
            }
        } else if (plan.has_aggregate) {
            for (const auto &item : plan.select_items) {
                if (!item.is_aggregate) {
                    throw RMDBError("Non-aggregate columns require GROUP BY");
                }
            }
        }

        for (const auto &cond : plan.having_conditions) {
            if (cond.lhs.kind == OperandKind::Column &&
                !column_in_group_by(cond.lhs.column, plan.group_by_columns) &&
                plan.has_group_by) {
                throw RMDBError("HAVING columns must appear in GROUP BY");
            }
            if (cond.rhs.kind == OperandKind::Column &&
                !column_in_group_by(cond.rhs.column, plan.group_by_columns) &&
                plan.has_group_by) {
                throw RMDBError("HAVING columns must appear in GROUP BY");
            }
        }
    }

    static std::string qualified_name(const std::string &table_name, const std::string &column_name) {
        return table_name + "." + column_name;
    }

    static bool evaluate_where_condition(const Condition &condition, const RmRecord &record) {
        auto eval_operand = [&](const Operand &operand) -> ScalarValue {
            if (operand.kind == OperandKind::Literal) {
                return operand.literal;
            }
            return read_scalar_from_record(operand.column.meta, record);
        };
        return compare_result_with_op(compare_scalar_values(eval_operand(condition.lhs), eval_operand(condition.rhs)),
                                      condition.op);
    }

    static ScalarValue evaluate_group_operand(const Operand &operand,
                                              const GroupState &group,
                                              const QueryPlan &plan) {
        if (operand.kind == OperandKind::Literal) {
            return operand.literal;
        }
        if (operand.kind == OperandKind::Aggregate) {
            return group.aggs.at(operand.aggregate.key).result();
        }
        for (size_t i = 0; i < plan.group_by_columns.size(); ++i) {
            if (plan.group_by_columns[i].meta.name == operand.column.meta.name) {
                return group.group_values[i];
            }
        }
        throw RMDBError("Column is not available in grouped result: " + operand.column.meta.name);
    }

    std::vector<ResultRow> build_result_rows(const QueryPlan &plan) const {
        auto fh_it = sm_manager_->fhs_.find(plan.table_name);
        if (fh_it == sm_manager_->fhs_.end()) {
            throw TableNotFoundError(plan.table_name);
        }
        RmFileHandle *fh = fh_it->second.get();

        if (!plan.has_aggregate && !plan.has_group_by) {
            return build_plain_rows(plan, fh);
        }
        return build_group_rows(plan, fh);
    }

    std::vector<ResultRow> build_plain_rows(const QueryPlan &plan, RmFileHandle *fh) const {
        std::vector<ResultRow> rows;
        for (RmScan scan(fh); !scan.is_end(); scan.next()) {
            auto record = fh->get_record(scan.rid(), nullptr);
            bool matched = true;
            for (const auto &cond : plan.where_conditions) {
                if (!evaluate_where_condition(cond, *record)) {
                    matched = false;
                    break;
                }
            }
            if (!matched) {
                continue;
            }

            ResultRow row;
            for (const auto &item : plan.select_items) {
                ScalarValue value = read_scalar_from_record(item.column.meta, *record);
                row.values.push_back(value);
                row.lookup[item.header] = value;
                row.lookup[item.column.meta.name] = value;
                row.lookup[qualified_name(item.column.meta.tab_name, item.column.meta.name)] = value;
            }
            for (const auto &entry : plan.columns_by_name) {
                ScalarValue value = read_scalar_from_record(entry.second.meta, *record);
                row.lookup[entry.first] = value;
                row.lookup[qualified_name(entry.second.meta.tab_name, entry.first)] = value;
            }
            rows.push_back(std::move(row));
        }
        apply_order_limit(plan, rows);
        return rows;
    }

    std::vector<ResultRow> build_group_rows(const QueryPlan &plan, RmFileHandle *fh) const {
        std::vector<GroupState> groups;
        std::unordered_map<std::string, size_t> group_indexes;
        bool saw_row = false;

        auto ensure_group = [&](const std::vector<ScalarValue> &group_values) -> GroupState & {
            std::string key;
            for (const auto &value : group_values) {
                key += scalar_to_key(value);
                key.push_back('|');
            }
            auto it = group_indexes.find(key);
            if (it == group_indexes.end()) {
                GroupState group;
                group.group_values = group_values;
                for (const auto &agg : plan.aggregate_refs) {
                    AggAccumulator acc;
                    acc.type = agg.type;
                    if (!agg.star) {
                        acc.input_type = agg.column.meta.type;
                    }
                    group.aggs.emplace(agg.key, acc);
                }
                groups.push_back(std::move(group));
                size_t index = groups.size() - 1;
                group_indexes.emplace(key, index);
                return groups[index];
            }
            return groups[it->second];
        };

        for (RmScan scan(fh); !scan.is_end(); scan.next()) {
            auto record = fh->get_record(scan.rid(), nullptr);
            bool matched = true;
            for (const auto &cond : plan.where_conditions) {
                if (!evaluate_where_condition(cond, *record)) {
                    matched = false;
                    break;
                }
            }
            if (!matched) {
                continue;
            }
            saw_row = true;
            std::vector<ScalarValue> group_values;
            for (const auto &group_col : plan.group_by_columns) {
                group_values.push_back(read_scalar_from_record(group_col.meta, *record));
            }
            GroupState &group = ensure_group(group_values);
            for (const auto &agg : plan.aggregate_refs) {
                if (agg.star) {
                    group.aggs.at(agg.key).add(std::nullopt);
                } else {
                    group.aggs.at(agg.key).add(read_scalar_from_record(agg.column.meta, *record));
                }
            }
        }

        if (!saw_row && plan.aggregate_refs.size() > 0 && !plan.has_group_by) {
            GroupState group;
            for (const auto &agg : plan.aggregate_refs) {
                AggAccumulator acc;
                acc.type = agg.type;
                if (!agg.star) {
                    acc.input_type = agg.column.meta.type;
                }
                group.aggs.emplace(agg.key, acc);
            }
            groups.push_back(std::move(group));
        }

        std::vector<ResultRow> rows;
        for (const auto &group : groups) {
            bool having_pass = true;
            for (const auto &cond : plan.having_conditions) {
                ScalarValue lhs = evaluate_group_operand(cond.lhs, group, plan);
                ScalarValue rhs = evaluate_group_operand(cond.rhs, group, plan);
                if (!compare_result_with_op(compare_scalar_values(lhs, rhs), cond.op)) {
                    having_pass = false;
                    break;
                }
            }
            if (!having_pass) {
                continue;
            }

            ResultRow row;
            for (const auto &item : plan.select_items) {
                ScalarValue value;
                if (item.is_aggregate) {
                    value = group.aggs.at(item.aggregate.key).result();
                    row.lookup[item.aggregate.key] = value;
                } else {
                    bool found = false;
                    for (size_t i = 0; i < plan.group_by_columns.size(); ++i) {
                        if (plan.group_by_columns[i].meta.name == item.column.meta.name) {
                            value = group.group_values[i];
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        throw RMDBError("Column is not available in grouped result: " + item.column.meta.name);
                    }
                }
                row.values.push_back(value);
                row.lookup[item.header] = value;
                if (item.is_aggregate) {
                    row.lookup[item.aggregate.default_header] = value;
                } else {
                    row.lookup[item.column.meta.name] = value;
                    row.lookup[qualified_name(item.column.meta.tab_name, item.column.meta.name)] = value;
                }
            }
            rows.push_back(std::move(row));
        }

        apply_order_limit(plan, rows);
        return rows;
    }

    static void apply_order_limit(const QueryPlan &plan, std::vector<ResultRow> &rows) {
        if (!plan.order_by_items.empty()) {
            std::stable_sort(rows.begin(), rows.end(), [&](const auto &lhs, const auto &rhs) {
                for (const auto &item : plan.order_by_items) {
                    auto lhs_it = lhs.lookup.find(item.name);
                    auto rhs_it = rhs.lookup.find(item.name);
                    if (lhs_it == lhs.lookup.end() || rhs_it == rhs.lookup.end()) {
                        throw RMDBError("ORDER BY column not found: " + item.name);
                    }
                    int cmp = compare_scalar_values(lhs_it->second, rhs_it->second);
                    if (cmp == 0) {
                        continue;
                    }
                    return item.desc ? (cmp > 0) : (cmp < 0);
                }
                return false;
            });
        }
        if (plan.limit.has_value() && static_cast<int>(rows.size()) > *plan.limit) {
            rows.resize(*plan.limit);
        }
    }

    static void print_rows(const std::vector<std::string> &headers,
                           const std::vector<ResultRow> &rows,
                           Context *context) {
        RecordPrinter printer(headers.size());
        printer.print_separator(context);
        printer.print_record(headers, context);
        printer.print_separator(context);

        std::fstream outfile;
        if (output_file_enabled.load()) {
            outfile.open("output.txt", std::ios::out | std::ios::app);
            outfile << "|";
            for (const auto &header : headers) {
                outfile << " " << header << " |";
            }
            outfile << "\n";
        }

        for (const auto &row : rows) {
            std::vector<std::string> output_cols;
            output_cols.reserve(row.values.size());
            for (const auto &value : row.values) {
                output_cols.push_back(scalar_to_string(value));
            }
            printer.print_record(output_cols, context);
            if (outfile.is_open()) {
                outfile << "|";
                for (const auto &output : output_cols) {
                    outfile << " " << output << " |";
                }
                outfile << "\n";
            }
        }
        if (outfile.is_open()) {
            outfile.close();
        }
        printer.print_separator(context);
        RecordPrinter::print_record_count(rows.size(), context);
    }
};

}  // namespace

bool AggregateQueryHandler::can_handle(const std::string &sql) const {
    if (!starts_with_keyword(sql, "SELECT")) {
        return false;
    }
    std::string upper_sql = upper(trim(sql));
    if (upper_sql.find("COUNT(") == std::string::npos && upper_sql.find("MAX(") == std::string::npos &&
        upper_sql.find("MIN(") == std::string::npos && upper_sql.find("SUM(") == std::string::npos &&
        upper_sql.find("AVG(") == std::string::npos && upper_sql.find(" GROUP BY ") == std::string::npos &&
        upper_sql.find(" HAVING ") == std::string::npos && upper_sql.find(" ORDER BY ") == std::string::npos &&
        upper_sql.find(" LIMIT ") == std::string::npos) {
        return false;
    }

    auto from_pos = find_keyword_outside_quotes(sql, "FROM");
    if (!from_pos.has_value()) {
        return false;
    }
    size_t segment_begin = *from_pos + 4;
    size_t segment_end = sql.size();
    for (const char *keyword : {"WHERE", "GROUP", "HAVING", "ORDER", "LIMIT", ";"}) {
        auto pos = find_keyword_outside_quotes(sql.substr(segment_begin), keyword);
        if (pos.has_value()) {
            segment_end = std::min(segment_end, segment_begin + *pos);
        }
    }
    std::string from_segment = upper(sql.substr(segment_begin, segment_end - segment_begin));
    if (from_segment.find("JOIN") != std::string::npos || from_segment.find(',') != std::string::npos) {
        return false;
    }
    return true;
}

void AggregateQueryHandler::execute_sql(const std::string &sql, Context *context) const {
    AggregateQueryExecutor executor(sm_manager_);
    QueryPlan plan = executor.build_plan(sql);
    executor.execute(plan, context);
}
