#include "execution/semi_join_query_handler.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <memory>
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
            throw RMDBError("Unsupported token in SEMI JOIN query: " + std::string(1, ch));
        }
        tokens.push_back({Token::Type::End, ""});
        return tokens;
    }
};

struct ColumnRef {
    std::string table_name;
    std::string column_name;
};

struct SelectItem {
    bool select_all = false;
    ColumnRef column;
};

struct ParsedSemiJoinQuery {
    std::vector<SelectItem> select_items;
    std::string left_table;
    std::string right_table;
    ColumnRef left_join_col;
    std::string op;
    ColumnRef right_join_col;
};

class SemiJoinParser {
   public:
    ParsedSemiJoinQuery parse(const std::string &sql) const {
        TokenStream ts(sql);
        ParsedSemiJoinQuery query;
        ts.expect_keyword("SELECT", "SELECT expected");
        query.select_items = parse_select_items(ts);
        ts.expect_keyword("FROM", "FROM expected");
        query.left_table = ts.expect(Token::Type::Identifier, "Left table name expected").text;
        ts.expect_keyword("SEMI", "SEMI expected after left table");
        ts.expect_keyword("JOIN", "JOIN expected after SEMI");
        query.right_table = ts.expect(Token::Type::Identifier, "Right table name expected").text;
        ts.expect_keyword("ON", "ON expected after SEMI JOIN");
        query.left_join_col = parse_column_ref(ts);
        query.op = ts.expect(Token::Type::Operator, "Comparison operator expected in ON clause").text;
        query.right_join_col = parse_column_ref(ts);
        ts.try_consume(Token::Type::Semicolon);
        if (ts.peek().type != Token::Type::End) {
            throw RMDBError("Unexpected token after SEMI JOIN query: " + ts.peek().text);
        }
        return query;
    }

   private:
    static ColumnRef parse_column_ref(TokenStream &ts) {
        auto first = ts.expect(Token::Type::Identifier, "Column name expected");
        if (ts.try_consume(Token::Type::Dot)) {
            auto second = ts.expect(Token::Type::Identifier, "Column name expected after '.'");
            return {first.text, second.text};
        }
        return {"", first.text};
    }

    static std::vector<SelectItem> parse_select_items(TokenStream &ts) {
        std::vector<SelectItem> items;
        while (true) {
            SelectItem item;
            if (ts.try_consume(Token::Type::Star)) {
                item.select_all = true;
            } else {
                item.column = parse_column_ref(ts);
            }
            items.push_back(item);
            if (!ts.try_consume(Token::Type::Comma)) {
                break;
            }
        }
        return items;
    }
};

ColumnRef resolve_column(const ColumnRef &column, const std::string &default_table) {
    if (!column.table_name.empty()) {
        return column;
    }
    return {default_table, column.column_name};
}

const ColMeta &require_column(const TabMeta &tab, const std::string &column_name) {
    auto it = std::find_if(tab.cols.begin(), tab.cols.end(), [&](const ColMeta &col) {
        return col.name == column_name;
    });
    if (it == tab.cols.end()) {
        throw ColumnNotFoundError(tab.name + "." + column_name);
    }
    return *it;
}

struct ScalarValue {
    ColType type = TYPE_INT;
    int int_val = 0;
    float float_val = 0;
    std::string str_val;
};

ScalarValue read_scalar_from_record(const ColMeta &col, const RmRecord &record) {
    const char *data = record.data + col.offset;
    if (col.type == TYPE_INT) {
        ScalarValue value;
        value.type = TYPE_INT;
        value.int_val = *reinterpret_cast<const int *>(data);
        return value;
    }
    if (col.type == TYPE_FLOAT) {
        ScalarValue value;
        value.type = TYPE_FLOAT;
        value.float_val = *reinterpret_cast<const float *>(data);
        return value;
    }
    ScalarValue value;
    value.type = TYPE_STRING;
    value.str_val = std::string(data, col.len);
    value.str_val.resize(strlen(value.str_val.c_str()));
    return value;
}

std::string scalar_to_string(const ScalarValue &value) {
    if (value.type == TYPE_INT) {
        return std::to_string(value.int_val);
    }
    if (value.type == TYPE_FLOAT) {
        return std::to_string(value.float_val);
    }
    return value.str_val;
}

int compare_scalar_values(const ScalarValue &lhs, const ScalarValue &rhs) {
    if (lhs.type != rhs.type) {
        throw IncompatibleTypeError(coltype2str(lhs.type), coltype2str(rhs.type));
    }
    if (lhs.type == TYPE_INT) {
        return (lhs.int_val > rhs.int_val) - (lhs.int_val < rhs.int_val);
    }
    if (lhs.type == TYPE_FLOAT) {
        return (lhs.float_val > rhs.float_val) - (lhs.float_val < rhs.float_val);
    }
    return (lhs.str_val > rhs.str_val) - (lhs.str_val < rhs.str_val);
}

bool compare_result(int cmp, const std::string &op) {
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

struct SemiJoinPlan {
    std::string left_table;
    std::string right_table;
    const ColMeta *left_join_col = nullptr;
    const ColMeta *right_join_col = nullptr;
    std::string join_op;
    std::vector<const ColMeta *> output_cols;
    std::vector<std::string> headers;
};

class SemiJoinExecutor {
   public:
    explicit SemiJoinExecutor(SmManager *sm_manager) : sm_manager_(sm_manager) {}

    SemiJoinPlan build_plan(const std::string &sql) const {
        SemiJoinParser parser;
        ParsedSemiJoinQuery parsed = parser.parse(sql);

        SemiJoinPlan plan;
        plan.left_table = parsed.left_table;
        plan.right_table = parsed.right_table;

        const TabMeta &left_tab = sm_manager_->db_.get_table(plan.left_table);
        const TabMeta &right_tab = sm_manager_->db_.get_table(plan.right_table);

        ColumnRef left_join_col = resolve_column(parsed.left_join_col, plan.left_table);
        ColumnRef right_join_col = resolve_column(parsed.right_join_col, plan.right_table);
        if (left_join_col.table_name != plan.left_table || right_join_col.table_name != plan.right_table) {
            throw RMDBError("SEMI JOIN ON clause must compare left-table column with right-table column");
        }

        plan.left_join_col = &require_column(left_tab, left_join_col.column_name);
        plan.right_join_col = &require_column(right_tab, right_join_col.column_name);
        if (plan.left_join_col->type != plan.right_join_col->type) {
            throw IncompatibleTypeError(coltype2str(plan.left_join_col->type), coltype2str(plan.right_join_col->type));
        }
        plan.join_op = parsed.op;

        if (parsed.select_items.size() == 1 && parsed.select_items[0].select_all) {
            for (const auto &col : left_tab.cols) {
                plan.output_cols.push_back(&col);
                plan.headers.push_back(col.name);
            }
            return plan;
        }

        for (const auto &item : parsed.select_items) {
            ColumnRef resolved = resolve_column(item.column, plan.left_table);
            if (resolved.table_name != plan.left_table) {
                throw RMDBError("SEMI JOIN can only project columns from the left table");
            }
            const ColMeta &col = require_column(left_tab, resolved.column_name);
            plan.output_cols.push_back(&col);
            plan.headers.push_back(col.name);
        }
        return plan;
    }

    void execute(const SemiJoinPlan &plan, Context *context) const {
        auto left_fh_it = sm_manager_->fhs_.find(plan.left_table);
        auto right_fh_it = sm_manager_->fhs_.find(plan.right_table);
        if (left_fh_it == sm_manager_->fhs_.end()) {
            throw TableNotFoundError(plan.left_table);
        }
        if (right_fh_it == sm_manager_->fhs_.end()) {
            throw TableNotFoundError(plan.right_table);
        }

        RmFileHandle *left_fh = left_fh_it->second.get();
        RmFileHandle *right_fh = right_fh_it->second.get();

        std::vector<std::vector<std::string>> rows;
        for (RmScan left_scan(left_fh); !left_scan.is_end(); left_scan.next()) {
            auto left_record = left_fh->get_record(left_scan.rid(), nullptr);
            ScalarValue left_key = read_scalar_from_record(*plan.left_join_col, *left_record);
            bool matched = false;
            for (RmScan right_scan(right_fh); !right_scan.is_end(); right_scan.next()) {
                auto right_record = right_fh->get_record(right_scan.rid(), nullptr);
                ScalarValue right_key = read_scalar_from_record(*plan.right_join_col, *right_record);
                if (compare_result(compare_scalar_values(left_key, right_key), plan.join_op)) {
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                continue;
            }
            std::vector<std::string> output_row;
            output_row.reserve(plan.output_cols.size());
            for (const auto *col : plan.output_cols) {
                output_row.push_back(scalar_to_string(read_scalar_from_record(*col, *left_record)));
            }
            rows.push_back(std::move(output_row));
        }

        print_rows(plan.headers, rows, context);
    }

   private:
    SmManager *sm_manager_;

    static void print_rows(const std::vector<std::string> &headers,
                           const std::vector<std::vector<std::string>> &rows,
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
            printer.print_record(row, context);
            if (outfile.is_open()) {
                outfile << "|";
                for (const auto &col : row) {
                    outfile << " " << col << " |";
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

bool SemiJoinQueryHandler::can_handle(const std::string &sql) const {
    return starts_with_keyword(sql, "SELECT") && upper(sql).find(" SEMI JOIN ") != std::string::npos;
}

void SemiJoinQueryHandler::execute_sql(const std::string &sql, Context *context) const {
    SemiJoinExecutor executor(sm_manager_);
    SemiJoinPlan plan = executor.build_plan(sql);
    executor.execute(plan, context);
}
