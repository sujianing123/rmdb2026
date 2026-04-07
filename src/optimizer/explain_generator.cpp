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

    std::string display_name() const {
        return alias.empty() ? table_name : alias;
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
    enum class Type { Filter = 0, Join = 1, Project = 2, Scan = 3 };

    Type type;
    std::string label;
    std::string order_key;
    std::set<std::string> tables;
    std::vector<std::string> join_condition_texts;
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
            return {info.ref.table_name, info.ref.display_name(), column.name};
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
        return {matched->ref.table_name, matched->ref.display_name(), column.name};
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

        std::unordered_map<std::string, std::set<std::string>> required_columns;
        if (!query.select_all && query.tables.size() > 1) {
            for (const auto &column : resolved_select_columns_) {
                required_columns[column.table_name].insert(column.column_name);
            }
            for (const auto &cond : resolved_conditions_) {
                if (cond.lhs.is_column) {
                    required_columns[cond.lhs.column.table_name].insert(cond.lhs.column.column_name);
                }
                if (cond.rhs.is_column) {
                    required_columns[cond.rhs.column.table_name].insert(cond.rhs.column.column_name);
                }
            }
        }

        std::unordered_map<std::string, std::shared_ptr<ExplainPlanNode>> table_nodes;
        for (const auto &entry : tables_by_name_) {
            const auto &info = entry.second;
            auto scan = std::make_shared<ExplainPlanNode>();
            scan->type = ExplainPlanNode::Type::Scan;
            scan->label = "Scan(table=" + info.ref.table_name + ")";
            scan->order_key = info.ref.table_name;
            scan->tables = {info.ref.table_name};
            std::shared_ptr<ExplainPlanNode> node = scan;

            auto required_it = required_columns.find(info.ref.table_name);
            if (required_it != required_columns.end() && required_it->second.size() < info.columns.size()) {
                auto project = std::make_shared<ExplainPlanNode>();
                project->type = ExplainPlanNode::Type::Project;
                project->tables = node->tables;
                auto project_cols = project_columns_for_table(info.ref.table_name, required_it->second);
                project->label = "Project(columns=[" + join_strings(project_cols) + "])";
                project->order_key = join_strings(project_cols);
                project->children.push_back(node);
                node = project;
            }

            auto filter_it = local_filters.find(info.ref.table_name);
            if (filter_it != local_filters.end() && !filter_it->second.empty()) {
                auto filter = std::make_shared<ExplainPlanNode>();
                filter->type = ExplainPlanNode::Type::Filter;
                filter->tables = node->tables;
                auto cond_texts = condition_texts(filter_it->second);
                filter->label = "Filter(condition=[" + join_strings(cond_texts) + "])";
                filter->order_key = join_strings(cond_texts);
                filter->children.push_back(node);
                node = filter;
            }
            table_nodes[info.ref.table_name] = node;
        }

        std::shared_ptr<ExplainPlanNode> joined = build_join_tree(table_nodes, join_conditions);

        auto root = std::make_shared<ExplainPlanNode>();
        root->type = ExplainPlanNode::Type::Project;
        root->tables = joined->tables;
        if (query.select_all) {
            root->label = "Project(columns=[*])";
            root->order_key = "*";
        } else {
            auto root_cols = projection_columns_for_root();
            root->label = "Project(columns=[" + join_strings(root_cols) + "])";
            root->order_key = join_strings(root_cols);
        }
        root->children.push_back(joined);
        return root;
    }

    std::vector<std::string> project_columns_for_table(const std::string &table_name,
                                                       const std::set<std::string> &columns) const {
        std::vector<std::string> result;
        const auto &info = tables_by_name_.at(table_name);
        for (const auto &column_name : columns) {
            result.push_back(info.ref.display_name() + "." + column_name);
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    std::vector<std::string> projection_columns_for_root() const {
        std::vector<std::string> result;
        for (const auto &column : resolved_select_columns_) {
            result.push_back(column.qualified_name());
        }
        std::sort(result.begin(), result.end());
        return result;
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

    static std::string join_strings(const std::vector<std::string> &items) {
        std::ostringstream oss;
        for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0) {
                oss << ",";
            }
            oss << items[i];
        }
        return oss.str();
    }

    double estimate_join_cardinality(const std::set<std::string> &current_tables,
                                     const std::string &candidate_table,
                                     double current_cardinality,
                                     const std::vector<ExplainCondition> &join_conditions) const {
        double candidate_cardinality = static_cast<double>(tables_by_name_.at(candidate_table).cardinality);
        double estimate = std::max(1.0, current_cardinality) * std::max(1.0, candidate_cardinality);
        bool connected = false;
        for (const auto &cond : join_conditions) {
            if (!cond.is_join_condition()) {
                continue;
            }
            bool lhs_in_current = current_tables.count(cond.lhs.column.table_name) != 0;
            bool rhs_in_current = current_tables.count(cond.rhs.column.table_name) != 0;
            bool lhs_is_candidate = cond.lhs.column.table_name == candidate_table;
            bool rhs_is_candidate = cond.rhs.column.table_name == candidate_table;
            if ((lhs_in_current && rhs_is_candidate) || (rhs_in_current && lhs_is_candidate)) {
                connected = true;
                double left = static_cast<double>(tables_by_name_.at(cond.lhs.column.table_name).cardinality);
                double right = static_cast<double>(tables_by_name_.at(cond.rhs.column.table_name).cardinality);
                if (cond.op == "=") {
                    estimate /= std::max(1.0, std::max(left, right));
                } else {
                    estimate /= 3.0;
                }
            }
        }
        if (!connected) {
            estimate *= 1000.0;
        }
        return std::max(1.0, estimate);
    }

    std::shared_ptr<ExplainPlanNode> make_join_node(std::shared_ptr<ExplainPlanNode> left,
                                                    std::shared_ptr<ExplainPlanNode> right,
                                                    std::vector<ExplainCondition> conds) const {
        auto join = std::make_shared<ExplainPlanNode>();
        join->type = ExplainPlanNode::Type::Join;
        join->children = {std::move(left), std::move(right)};
        join->tables = join->children[0]->tables;
        join->tables.insert(join->children[1]->tables.begin(), join->children[1]->tables.end());
        std::vector<std::string> tables(join->tables.begin(), join->tables.end());
        std::sort(tables.begin(), tables.end());
        join->join_condition_texts = condition_texts(conds);
        join->label =
            "Join(tables=[" + join_strings(tables) + "],condition=[" + join_strings(join->join_condition_texts) + "])";
        join->order_key = join_strings(tables);
        return join;
    }

    void refresh_join_label(const std::shared_ptr<ExplainPlanNode> &node) const {
        if (node->type != ExplainPlanNode::Type::Join) {
            return;
        }
        std::vector<std::string> tables(node->tables.begin(), node->tables.end());
        std::sort(tables.begin(), tables.end());
        std::sort(node->join_condition_texts.begin(), node->join_condition_texts.end());
        node->label =
            "Join(tables=[" + join_strings(tables) + "],condition=[" + join_strings(node->join_condition_texts) + "])";
    }

    bool attach_join_condition(const std::shared_ptr<ExplainPlanNode> &node, const ExplainCondition &condition) const {
        if (node->type != ExplainPlanNode::Type::Join) {
            return false;
        }
        auto referenced = condition.referenced_tables();
        if (!std::includes(node->tables.begin(), node->tables.end(), referenced.begin(), referenced.end())) {
            return false;
        }
        for (const auto &child : node->children) {
            if (attach_join_condition(child, condition)) {
                return true;
            }
        }
        node->join_condition_texts.push_back(condition.to_string());
        refresh_join_label(node);
        return true;
    }

    std::vector<ExplainCondition> pop_join_conditions(const std::set<std::string> &left_tables,
                                                      const std::set<std::string> &right_tables,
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
            bool lhs_in_right = right_tables.count(cond.lhs.column.table_name) != 0;
            bool rhs_in_right = right_tables.count(cond.rhs.column.table_name) != 0;
            if ((lhs_in_left && rhs_in_right) || (lhs_in_right && rhs_in_left)) {
                picked.push_back(cond);
                it = remaining->erase(it);
            } else {
                ++it;
            }
        }
        return picked;
    }

    std::shared_ptr<ExplainPlanNode> build_join_tree(
        std::unordered_map<std::string, std::shared_ptr<ExplainPlanNode>> &table_nodes,
        const std::vector<ExplainCondition> &join_conditions) const {
        std::vector<std::string> tables;
        for (const auto &entry : tables_by_name_) {
            tables.push_back(entry.first);
        }
        std::sort(tables.begin(), tables.end());
        if (tables.size() == 1) {
            return table_nodes.at(tables.front());
        }

        std::vector<ExplainCondition> remaining_join_conditions = join_conditions;
        double best_estimate = std::numeric_limits<double>::max();
        std::pair<std::string, std::string> best_pair{tables[0], tables[1]};
        for (size_t i = 0; i < tables.size(); ++i) {
            for (size_t j = i + 1; j < tables.size(); ++j) {
                std::set<std::string> left_tables{tables[i]};
                double estimate = estimate_join_cardinality(left_tables, tables[j],
                                                            static_cast<double>(tables_by_name_.at(tables[i]).cardinality),
                                                            join_conditions);
                if (estimate < best_estimate ||
                    (std::abs(estimate - best_estimate) < 1e-9 &&
                     std::pair<std::string, std::string>{tables[i], tables[j]} < best_pair)) {
                    best_estimate = estimate;
                    best_pair = {tables[i], tables[j]};
                }
            }
        }

        std::set<std::string> current_tables{best_pair.first, best_pair.second};
        auto current = make_join_node(table_nodes.at(best_pair.first), table_nodes.at(best_pair.second),
                                      pop_join_conditions({best_pair.first}, {best_pair.second},
                                                          &remaining_join_conditions));
        double current_cardinality = best_estimate;

        std::vector<std::string> remaining_tables;
        for (const auto &table : tables) {
            if (current_tables.count(table) == 0) {
                remaining_tables.push_back(table);
            }
        }

        while (!remaining_tables.empty()) {
            size_t best_index = 0;
            double best_next = std::numeric_limits<double>::max();
            for (size_t i = 0; i < remaining_tables.size(); ++i) {
                double estimate =
                    estimate_join_cardinality(current_tables, remaining_tables[i], current_cardinality, join_conditions);
                if (estimate < best_next ||
                    (std::abs(estimate - best_next) < 1e-9 && remaining_tables[i] < remaining_tables[best_index])) {
                    best_next = estimate;
                    best_index = i;
                }
            }
            std::string next_table = remaining_tables[best_index];
            current = make_join_node(current, table_nodes.at(next_table),
                                     pop_join_conditions(current_tables, {next_table}, &remaining_join_conditions));
            current_tables.insert(next_table);
            current_cardinality = best_next;
            remaining_tables.erase(remaining_tables.begin() + static_cast<long>(best_index));
        }

        for (const auto &condition : remaining_join_conditions) {
            attach_join_condition(current, condition);
        }
        return current;
    }

    static int node_rank(ExplainPlanNode::Type type) {
        return static_cast<int>(type);
    }

    std::string render(const std::shared_ptr<ExplainPlanNode> &node, int depth = 0) const {
        std::string result(depth, '\t');
        result += node->label;
        result += '\n';
        auto children = node->children;
        std::sort(children.begin(), children.end(), [](const auto &lhs, const auto &rhs) {
            if (node_rank(lhs->type) != node_rank(rhs->type)) {
                return node_rank(lhs->type) < node_rank(rhs->type);
            }
            return lhs->order_key < rhs->order_key;
        });
        for (const auto &child : children) {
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
