#include "optimizer/explain_generator.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "errors.h"
#include "record/rm_scan.h"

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

std::string upper(const std::string &input) {
    std::string result = input;
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });
    return result;
}

bool is_identifier_start(char ch) {
    return std::isalpha(static_cast<unsigned char>(ch)) || ch == '_';
}

bool is_identifier_char(char ch) {
    return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_';
}

std::string reverse_op(const std::string &op) {
    if (op == "<") {
        return ">";
    }
    if (op == ">") {
        return "<";
    }
    if (op == "<=") {
        return ">=";
    }
    if (op == ">=") {
        return "<=";
    }
    return op;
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
                    throw RMDBError("Unterminated string literal in EXPLAIN");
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
            throw RMDBError("Unsupported token in EXPLAIN: " + std::string(1, ch));
        }
        tokens.push_back({Token::Type::End, ""});
        return tokens;
    }
};

struct UnresolvedColumn {
    std::string qualifier;
    std::string name;
};

struct UnresolvedOperand {
    bool is_column = false;
    UnresolvedColumn column;
    std::string literal;
};

struct UnresolvedCondition {
    UnresolvedOperand lhs;
    std::string op;
    UnresolvedOperand rhs;
};

struct ExplainTableRef {
    std::string table_name;
    std::string alias;

    std::string reference_name() const {
        return alias.empty() ? table_name : alias;
    }

    std::string qualified_table_name() const {
        return alias.empty() ? table_name : table_name + " " + alias;
    }
};

struct ExplainColumn {
    std::string table_name;
    std::string alias_or_name;
    std::string column_name;

    std::string qualified_name() const {
        return alias_or_name + "." + column_name;
    }
};

struct ExplainOperand {
    bool is_column = false;
    ExplainColumn column;
    std::string literal;
};

struct ExplainCondition {
    ExplainOperand lhs;
    std::string op;
    ExplainOperand rhs;

    std::string to_string() const {
        std::string left = lhs.is_column ? lhs.column.qualified_name() : lhs.literal;
        std::string right = rhs.is_column ? rhs.column.qualified_name() : rhs.literal;
        return left + op + right;
    }

    bool is_join_condition() const {
        return lhs.is_column && rhs.is_column && lhs.column.table_name != rhs.column.table_name;
    }

    std::set<std::string> referenced_tables() const {
        std::set<std::string> tables;
        if (lhs.is_column) {
            tables.insert(lhs.column.table_name);
        }
        if (rhs.is_column) {
            tables.insert(rhs.column.table_name);
        }
        return tables;
    }
};

struct ExplainQuery {
    bool select_all = false;
    std::vector<UnresolvedColumn> select_columns;
    std::vector<ExplainTableRef> tables;
    std::vector<UnresolvedCondition> conditions;
};

struct ExplainPlanNode {
    enum class Type { Project = 0, Join = 1, Filter = 2, Scan = 3 };

    Type type;
    std::string label;
    std::set<std::string> tables;
    std::vector<std::shared_ptr<ExplainPlanNode>> children;
};

class ExplainBuilder {
   public:
    explicit ExplainBuilder(SmManager *sm_manager) : sm_manager_(sm_manager) {}

    std::string build(const std::string &sql) {
        ExplainQuery query = parse(sql);
        resolve(query);
        auto plan = build_plan(query);
        return render(plan);
    }

   private:
    struct TableInfo {
        ExplainTableRef ref;
        size_t cardinality = 0;
        std::vector<std::string> columns;
        std::set<std::string> column_set;
    };

    SmManager *sm_manager_;
    std::unordered_map<std::string, TableInfo> tables_by_name_;
    std::unordered_map<std::string, std::string> alias_to_table_;
    std::vector<ExplainColumn> resolved_select_columns_;
    std::vector<ExplainCondition> resolved_conditions_;

    ExplainQuery parse(const std::string &sql) {
        TokenStream ts(trim(sql));
        ts.expect_keyword("EXPLAIN", "EXPLAIN statement expected");
        ts.expect_keyword("SELECT", "SELECT statement expected after EXPLAIN");

        ExplainQuery query;
        if (ts.try_consume(Token::Type::Star)) {
            query.select_all = true;
        } else {
            while (true) {
                query.select_columns.push_back(parse_unresolved_column(ts));
                if (!ts.try_consume(Token::Type::Comma)) {
                    break;
                }
            }
        }

        ts.expect_keyword("FROM", "FROM clause expected in EXPLAIN");
        query.tables.push_back(parse_table_ref(ts));
        while (true) {
            if (ts.try_consume(Token::Type::Comma)) {
                query.tables.push_back(parse_table_ref(ts));
                continue;
            }
            if (ts.try_consume_keyword("JOIN")) {
                query.tables.push_back(parse_table_ref(ts));
                if (ts.try_consume_keyword("ON")) {
                    query.conditions.push_back(parse_condition(ts));
                    while (ts.try_consume_keyword("AND")) {
                        query.conditions.push_back(parse_condition(ts));
                    }
                }
                continue;
            }
            break;
        }

        if (ts.try_consume_keyword("WHERE")) {
            query.conditions.push_back(parse_condition(ts));
            while (ts.try_consume_keyword("AND")) {
                query.conditions.push_back(parse_condition(ts));
            }
        }

        ts.try_consume(Token::Type::Semicolon);
        if (ts.peek().type != Token::Type::End) {
            throw RMDBError("Unexpected token after EXPLAIN query: " + ts.peek().text);
        }
        return query;
    }

    UnresolvedColumn parse_unresolved_column(TokenStream &ts) {
        auto first = ts.expect(Token::Type::Identifier, "Column name expected in EXPLAIN");
        if (ts.try_consume(Token::Type::Dot)) {
            auto second = ts.expect(Token::Type::Identifier, "Column name expected after '.'");
            return {first.text, second.text};
        }
        return {"", first.text};
    }

    ExplainTableRef parse_table_ref(TokenStream &ts) {
        auto name = ts.expect(Token::Type::Identifier, "Table name expected in EXPLAIN FROM clause");
        ExplainTableRef ref{name.text, ""};
        if (ts.try_consume_keyword("AS")) {
            ref.alias = ts.expect(Token::Type::Identifier, "Alias expected after AS").text;
        } else if (ts.peek().type == Token::Type::Identifier) {
            std::string keyword = upper(ts.peek().text);
            if (keyword != "JOIN" && keyword != "ON" && keyword != "WHERE" && keyword != "AND") {
                ref.alias = ts.consume().text;
            }
        }
        return ref;
    }

    UnresolvedOperand parse_operand(TokenStream &ts) {
        UnresolvedOperand operand;
        if (ts.peek().type == Token::Type::Identifier) {
            operand.is_column = true;
            operand.column = parse_unresolved_column(ts);
            return operand;
        }
        if (ts.peek().type == Token::Type::Number || ts.peek().type == Token::Type::String) {
            operand.literal = ts.consume().text;
            return operand;
        }
        throw RMDBError("Operand expected in EXPLAIN condition");
    }

    UnresolvedCondition parse_condition(TokenStream &ts) {
        UnresolvedCondition condition;
        condition.lhs = parse_operand(ts);
        condition.op = ts.expect(Token::Type::Operator, "Comparison operator expected in EXPLAIN").text;
        condition.rhs = parse_operand(ts);
        return condition;
    }

    void resolve(const ExplainQuery &query) {
        tables_by_name_.clear();
        alias_to_table_.clear();
        resolved_select_columns_.clear();
        resolved_conditions_.clear();

        for (const auto &table_ref : query.tables) {
            if (!sm_manager_->db_.is_table(table_ref.table_name)) {
                throw TableNotFoundError(table_ref.table_name);
            }
            if (!table_ref.alias.empty() && alias_to_table_.count(table_ref.alias) != 0) {
                throw RMDBError("Duplicate table alias in EXPLAIN: " + table_ref.alias);
            }
            const auto &tab = sm_manager_->db_.get_table(table_ref.table_name);
            TableInfo info;
            info.ref = table_ref;
            info.cardinality = count_table_rows(table_ref.table_name);
            for (const auto &col : tab.cols) {
                info.columns.push_back(col.name);
                info.column_set.insert(col.name);
            }
            tables_by_name_[table_ref.table_name] = info;
            alias_to_table_[table_ref.table_name] = table_ref.table_name;
            if (!table_ref.alias.empty()) {
                alias_to_table_[table_ref.alias] = table_ref.table_name;
            }
        }

        for (const auto &select_col : query.select_columns) {
            resolved_select_columns_.push_back(resolve_column(select_col));
        }
        for (const auto &cond : query.conditions) {
            resolved_conditions_.push_back(resolve_condition(cond));
        }
    }

    size_t count_table_rows(const std::string &table_name) const {
        auto fh_it = sm_manager_->fhs_.find(table_name);
        if (fh_it == sm_manager_->fhs_.end()) {
            throw TableNotFoundError(table_name);
        }
        size_t count = 0;
        for (RmScan scan(fh_it->second.get()); !scan.is_end(); scan.next()) {
            count++;
        }
        return count;
    }

    ExplainColumn resolve_column(const UnresolvedColumn &column) const {
        if (!column.qualifier.empty()) {
            auto alias_it = alias_to_table_.find(column.qualifier);
            if (alias_it == alias_to_table_.end()) {
                throw RMDBError("Unknown table or alias in EXPLAIN: " + column.qualifier);
            }
            const auto &info = tables_by_name_.at(alias_it->second);
            if (info.column_set.count(column.name) == 0) {
                throw ColumnNotFoundError(column.name);
            }
            return {info.ref.table_name, info.ref.reference_name(), column.name};
        }

        const TableInfo *matched = nullptr;
        for (const auto &entry : tables_by_name_) {
            if (entry.second.column_set.count(column.name) == 0) {
                continue;
            }
            if (matched != nullptr) {
                throw AmbiguousColumnError(column.name);
            }
            matched = &entry.second;
        }
        if (matched == nullptr) {
            throw ColumnNotFoundError(column.name);
        }
        return {matched->ref.table_name, matched->ref.reference_name(), column.name};
    }

    ExplainOperand resolve_operand(const UnresolvedOperand &operand) const {
        ExplainOperand resolved;
        if (operand.is_column) {
            resolved.is_column = true;
            resolved.column = resolve_column(operand.column);
        } else {
            resolved.literal = operand.literal;
        }
        return resolved;
    }

    ExplainCondition resolve_condition(const UnresolvedCondition &condition) const {
        ExplainCondition resolved{resolve_operand(condition.lhs), condition.op, resolve_operand(condition.rhs)};
        if (!resolved.lhs.is_column && resolved.rhs.is_column) {
            std::swap(resolved.lhs, resolved.rhs);
            resolved.op = reverse_op(resolved.op);
        }
        if (!resolved.lhs.is_column) {
            throw RMDBError("EXPLAIN conditions must reference at least one column");
        }
        return resolved;
    }

    std::shared_ptr<ExplainPlanNode> build_plan(const ExplainQuery &query) {
        std::unordered_map<std::string, std::vector<ExplainCondition>> local_filters;
        std::vector<ExplainCondition> join_conditions;
        for (const auto &cond : resolved_conditions_) {
            auto tables = cond.referenced_tables();
            if (tables.size() <= 1) {
                if (!tables.empty()) {
                    local_filters[*tables.begin()].push_back(cond);
                }
            } else {
                join_conditions.push_back(cond);
            }
        }

        auto joined = build_join_tree(query, local_filters, join_conditions);
        auto root = std::make_shared<ExplainPlanNode>();
        root->type = ExplainPlanNode::Type::Project;
        root->tables = joined->tables;
        if (query.select_all) {
            root->label = "Project(columns=[*])";
        } else {
            auto root_cols = projection_columns_for_root();
            root->label = "Project(columns=[" + join_strings(root_cols) + "])";
        }
        root->children.push_back(joined);
        return root;
    }

    std::vector<std::string> projection_columns_for_root() const {
        std::vector<std::string> result;
        for (const auto &column : resolved_select_columns_) {
            result.push_back(column.qualified_name());
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    bool get_local_index_cols(const std::string &table_name, const std::vector<ExplainCondition> &conditions,
                              std::vector<std::string> *index_cols) const {
        index_cols->clear();
        const auto &tab = sm_manager_->db_.get_table(table_name);
        size_t best_prefix = 0;
        for (const auto &index : tab.indexes) {
            size_t prefix = 0;
            bool seen_range = false;
            for (const auto &index_col : index.cols) {
                const ExplainCondition *eq_cond = nullptr;
                const ExplainCondition *range_cond = nullptr;
                for (const auto &cond : conditions) {
                    if (!cond.lhs.is_column || cond.lhs.column.table_name != table_name ||
                        cond.lhs.column.column_name != index_col.name || cond.rhs.is_column) {
                        continue;
                    }
                    if (cond.op == "=") {
                        eq_cond = &cond;
                        break;
                    }
                    if (cond.op == "<" || cond.op == "<=" || cond.op == ">" || cond.op == ">=") {
                        range_cond = &cond;
                    }
                }
                if (eq_cond != nullptr && !seen_range) {
                    prefix++;
                    continue;
                }
                if (range_cond != nullptr && !seen_range) {
                    prefix++;
                    seen_range = true;
                    break;
                }
                break;
            }
            if (prefix > best_prefix) {
                best_prefix = prefix;
                index_cols->clear();
                for (size_t i = 0; i < prefix; ++i) {
                    index_cols->push_back(index.cols[i].name);
                }
            }
        }
        return !index_cols->empty();
    }

    bool get_join_index_cols(const std::string &inner_table, const std::vector<ExplainCondition> &join_conditions,
                             const std::set<std::string> &outer_tables,
                             std::vector<std::string> *index_cols) const {
        index_cols->clear();
        const auto &tab = sm_manager_->db_.get_table(inner_table);
        size_t best_prefix = 0;
        for (const auto &index : tab.indexes) {
            size_t prefix = 0;
            for (const auto &index_col : index.cols) {
                bool matched = false;
                for (const auto &cond : join_conditions) {
                    if (!cond.is_join_condition() || cond.op != "=") {
                        continue;
                    }
                    bool lhs_is_inner = cond.lhs.column.table_name == inner_table &&
                                        cond.lhs.column.column_name == index_col.name &&
                                        outer_tables.count(cond.rhs.column.table_name) != 0;
                    bool rhs_is_inner = cond.rhs.column.table_name == inner_table &&
                                        cond.rhs.column.column_name == index_col.name &&
                                        outer_tables.count(cond.lhs.column.table_name) != 0;
                    if (lhs_is_inner || rhs_is_inner) {
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    break;
                }
                prefix++;
            }
            if (prefix > best_prefix) {
                best_prefix = prefix;
                index_cols->clear();
                for (size_t i = 0; i < prefix; ++i) {
                    index_cols->push_back(index.cols[i].name);
                }
            }
        }
        return !index_cols->empty();
    }

    std::string index_display_name(const std::string &table_name, const std::vector<std::string> &index_cols) const {
        return sm_manager_->get_index_display_name(table_name, index_cols);
    }

    std::vector<std::string> condition_texts(const std::vector<ExplainCondition> &conditions) const {
        std::vector<std::string> result;
        result.reserve(conditions.size());
        for (const auto &cond : conditions) {
            result.push_back(cond.to_string());
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    ExplainCondition orient_inner_condition(ExplainCondition condition, const std::string &inner_table) const {
        if (!condition.lhs.is_column || !condition.rhs.is_column) {
            return condition;
        }
        if (condition.lhs.column.table_name == inner_table) {
            return condition;
        }
        if (condition.rhs.column.table_name == inner_table) {
            std::swap(condition.lhs, condition.rhs);
            condition.op = reverse_op(condition.op);
        }
        return condition;
    }

    static std::string join_strings(const std::vector<std::string> &items, const std::string &sep = ",") {
        std::ostringstream oss;
        for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0) {
                oss << sep;
            }
            oss << items[i];
        }
        return oss.str();
    }

    std::vector<ExplainCondition> pop_join_conditions(const std::set<std::string> &left_tables,
                                                      const std::string &right_table,
                                                      std::vector<ExplainCondition> *remaining) const {
        std::vector<ExplainCondition> picked;
        auto it = remaining->begin();
        while (it != remaining->end()) {
            const auto &cond = *it;
            if (!cond.is_join_condition()) {
                ++it;
                continue;
            }
            bool lhs_in_left = left_tables.count(cond.lhs.column.table_name) != 0;
            bool rhs_in_left = left_tables.count(cond.rhs.column.table_name) != 0;
            bool lhs_in_right = cond.lhs.column.table_name == right_table;
            bool rhs_in_right = cond.rhs.column.table_name == right_table;
            if ((lhs_in_left && rhs_in_right) || (lhs_in_right && rhs_in_left)) {
                picked.push_back(cond);
                it = remaining->erase(it);
            } else {
                ++it;
            }
        }
        return picked;
    }

    std::shared_ptr<ExplainPlanNode> make_scan_node(const ExplainTableRef &ref, bool use_index,
                                                    const std::string &index_name = "") const {
        auto scan = std::make_shared<ExplainPlanNode>();
        scan->type = ExplainPlanNode::Type::Scan;
        scan->tables = {ref.table_name};
        scan->label = "Scan(table=" + ref.qualified_table_name() + ", type=" + (use_index ? "IndexScan" : "SeqScan");
        if (use_index) {
            scan->label += ", using_index=" + index_name;
        }
        scan->label += ")";
        return scan;
    }

    std::shared_ptr<ExplainPlanNode> wrap_filter(std::shared_ptr<ExplainPlanNode> child,
                                                 const std::vector<ExplainCondition> &conditions) const {
        if (conditions.empty()) {
            return child;
        }
        auto filter = std::make_shared<ExplainPlanNode>();
        filter->type = ExplainPlanNode::Type::Filter;
        filter->tables = child->tables;
        filter->label = "Filter(conditon=[" + join_strings(condition_texts(conditions)) + "])";
        filter->children.push_back(std::move(child));
        return filter;
    }

    std::shared_ptr<ExplainPlanNode> make_table_subtree(const ExplainTableRef &ref,
                                                        const std::vector<ExplainCondition> &local_conditions) const {
        std::vector<std::string> index_cols;
        bool use_index = get_local_index_cols(ref.table_name, local_conditions, &index_cols);
        auto scan = make_scan_node(ref, use_index, use_index ? index_display_name(ref.table_name, index_cols) : "");
        return wrap_filter(scan, local_conditions);
    }

    std::string subtree_display_name(const std::set<std::string> &tables) const {
        std::vector<std::string> names;
        for (const auto &ref_entry : tables_by_name_) {
            if (tables.count(ref_entry.first) != 0) {
                names.push_back(ref_entry.second.ref.qualified_table_name());
            }
        }
        std::sort(names.begin(), names.end());
        return join_strings(names, ",");
    }

    std::shared_ptr<ExplainPlanNode> build_join_tree(
        const ExplainQuery &query, const std::unordered_map<std::string, std::vector<ExplainCondition>> &local_filters,
        const std::vector<ExplainCondition> &join_conditions) const {
        const auto &first_ref = query.tables.front();
        auto current = make_table_subtree(first_ref, local_filters.count(first_ref.table_name) != 0
                                                         ? local_filters.at(first_ref.table_name)
                                                         : std::vector<ExplainCondition>{});
        std::set<std::string> joined_tables{first_ref.table_name};
        std::vector<ExplainCondition> remaining_join_conditions = join_conditions;

        for (size_t i = 1; i < query.tables.size(); ++i) {
            const auto &inner_ref = query.tables[i];
            auto join_conds = pop_join_conditions(joined_tables, inner_ref.table_name, &remaining_join_conditions);
            std::vector<ExplainCondition> index_cols_join_source = join_conds;
            std::vector<std::string> join_index_cols;
            bool use_inlj = get_join_index_cols(inner_ref.table_name, join_conds, joined_tables, &join_index_cols);

            std::shared_ptr<ExplainPlanNode> inner_subtree;
            std::string join_type = "MNLJ";
            if (use_inlj) {
                join_type = "INLJ";
                auto scan = make_scan_node(inner_ref, true, index_display_name(inner_ref.table_name, join_index_cols));
                std::vector<ExplainCondition> pushed_conditions;
                pushed_conditions.reserve(join_conds.size());
                for (const auto &cond : join_conds) {
                    pushed_conditions.push_back(orient_inner_condition(cond, inner_ref.table_name));
                }
                auto local_it = local_filters.find(inner_ref.table_name);
                if (local_it != local_filters.end()) {
                    pushed_conditions.insert(pushed_conditions.end(), local_it->second.begin(), local_it->second.end());
                }
                inner_subtree = wrap_filter(scan, pushed_conditions);
            } else {
                std::vector<ExplainCondition> local_conditions;
                auto local_it = local_filters.find(inner_ref.table_name);
                if (local_it != local_filters.end()) {
                    local_conditions = local_it->second;
                }
                inner_subtree = make_table_subtree(inner_ref, local_conditions);
            }

            auto join = std::make_shared<ExplainPlanNode>();
            join->type = ExplainPlanNode::Type::Join;
            join->tables = joined_tables;
            join->tables.insert(inner_ref.table_name);
            join->label = "Join(type=" + join_type + ", outer=" + subtree_display_name(joined_tables) + ", inner=" +
                          inner_ref.qualified_table_name() + ")";
            join->children.push_back(current);
            join->children.push_back(inner_subtree);
            current = join;
            joined_tables.insert(inner_ref.table_name);
        }

        if (!remaining_join_conditions.empty()) {
            current = wrap_filter(current, remaining_join_conditions);
        }
        return current;
    }

    std::string render(const std::shared_ptr<ExplainPlanNode> &node, int depth = 0) const {
        std::string result(depth, '\t');
        result += node->label;
        result += '\n';
        for (const auto &child : node->children) {
            result += render(child, depth + 1);
        }
        return result;
    }
};

}  // namespace

std::string ExplainGenerator::explain_sql(const std::string &sql) {
    ExplainBuilder builder(sm_manager_);
    return builder.build(sql);
}
