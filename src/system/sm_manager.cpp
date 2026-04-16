/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "sm_manager.h"

#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <memory>

#include "index/ix.h"
#include "record/rm.h"
#include "record_printer.h"
#include "recovery/log_manager.h"
#include "transaction/transaction_manager.h"

namespace {

std::vector<std::string> parse_csv_line(const std::string &line) {
    std::vector<std::string> fields;
    std::string cur;
    bool in_quotes = false;
    for (char ch : line) {
        if (ch == '"') {
            in_quotes = !in_quotes;
            continue;
        }
        if (ch == ',' && !in_quotes) {
            fields.push_back(cur);
            cur.clear();
            continue;
        }
        if (ch != '\r') {
            cur.push_back(ch);
        }
    }
    fields.push_back(cur);
    return fields;
}

std::unique_ptr<char[]> build_index_key_for_record(const IndexMeta &index, const RmRecord &record) {
    auto key = std::make_unique<char[]>(index.col_tot_len);
    int offset = 0;
    for (int i = 0; i < index.col_num; ++i) {
        memcpy(key.get() + offset, record.data + index.cols[i].offset, index.cols[i].len);
        offset += index.cols[i].len;
    }
    return key;
}

std::string make_index_display_name(const std::string &tab_name, const std::vector<std::string> &col_names,
                                    const std::string &explicit_name = "") {
    if (!explicit_name.empty()) {
        return explicit_name;
    }
    std::string name = "idx_" + tab_name;
    for (const auto &col_name : col_names) {
        name += "_" + col_name;
    }
    return name;
}

}  // namespace

/**
 * @description: 判断是否为一个文件夹
 * @return {bool} 返回是否为一个文件夹
 * @param {string&} db_name 数据库文件名称，与文件夹同名
 */
bool SmManager::is_dir(const std::string& db_name) {
    struct stat st;
    return stat(db_name.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

/**
 * @description: 创建数据库，所有的数据库相关文件都放在数据库同名文件夹下
 * @param {string&} db_name 数据库名称
 */
void SmManager::create_db(const std::string& db_name) {
    if (is_dir(db_name)) {
        throw DatabaseExistsError(db_name);
    }
    //为数据库创建一个子目录
    std::string cmd = "mkdir " + db_name;
    if (system(cmd.c_str()) < 0) {  // 创建一个名为db_name的目录
        throw UnixError();
    }
    if (chdir(db_name.c_str()) < 0) {  // 进入名为db_name的目录
        throw UnixError();
    }
    //创建系统目录
    DbMeta *new_db = new DbMeta();
    new_db->name_ = db_name;

    // 注意，此处ofstream会在当前目录创建(如果没有此文件先创建)和打开一个名为DB_META_NAME的文件
    std::ofstream ofs(DB_META_NAME);

    // 将new_db中的信息，按照定义好的operator<<操作符，写入到ofs打开的DB_META_NAME文件中
    ofs << *new_db;  // 注意：此处重载了操作符<<

    delete new_db;

    // 创建日志文件
    disk_manager_->create_file(LOG_FILE_NAME);
    int zero = 0;
    std::ofstream restart_file(RESTART_FILE_NAME, std::ios::binary | std::ios::trunc);
    restart_file.write(reinterpret_cast<const char *>(&zero), sizeof(int));

    // 回到根目录
    if (chdir("..") < 0) {
        throw UnixError();
    }
}

/**
 * @description: 删除数据库，同时需要清空相关文件以及数据库同名文件夹
 * @param {string&} db_name 数据库名称，与文件夹同名
 */
void SmManager::drop_db(const std::string& db_name) {
    if (!is_dir(db_name)) {
        throw DatabaseNotFoundError(db_name);
    }
    std::string cmd = "rm -r " + db_name;
    if (system(cmd.c_str()) < 0) {
        throw UnixError();
    }
}

/**
 * @description: 打开数据库，找到数据库对应的文件夹，并加载数据库元数据和相关文件
 * @param {string&} db_name 数据库名称，与文件夹同名
 */
void SmManager::open_db(const std::string& db_name) {
    if (!is_dir(db_name)) {
        throw DatabaseNotFoundError(db_name);
    }
    if (chdir(db_name.c_str()) < 0) {
        throw UnixError();
    }
    std::ifstream ifs(DB_META_NAME);
    if (!ifs.is_open()) {
        throw FileNotFoundError(DB_META_NAME);
    }
    db_ = DbMeta();
    ifs >> db_;
    fhs_.clear();
    ihs_.clear();
    index_display_names_.clear();
    for (auto &entry : db_.tabs_) {
        fhs_.emplace(entry.first, rm_manager_->open_file(entry.first));
        for (auto &index : entry.second.indexes) {
            auto ix_name = ix_manager_->get_index_name(entry.first, index.cols);
            ihs_.emplace(ix_name, ix_manager_->open_index(entry.first, index.cols));
            std::vector<std::string> col_names;
            for (const auto &col : index.cols) {
                col_names.push_back(col.name);
            }
            index_display_names_[ix_name] = make_index_display_name(entry.first, col_names);
        }
    }
}

/**
 * @description: 把数据库相关的元数据刷入磁盘中
 */
void SmManager::flush_meta() {
    // 默认清空文件
    std::ofstream ofs(DB_META_NAME);
    ofs << db_;
}

/**
 * @description: 关闭数据库并把数据落盘
 */
void SmManager::close_db() {
    flush_meta();
    for (auto &entry : fhs_) {
        rm_manager_->close_file(entry.second.get());
    }
    for (auto &entry : ihs_) {
        ix_manager_->close_index(entry.second.get());
    }
    fhs_.clear();
    ihs_.clear();
    if (chdir("..") < 0) {
        throw UnixError();
    }
}

/**
 * @description: 显示所有的表,通过测试需要将其结果写入到output.txt,详情看题目文档
 * @param {Context*} context 
 */
void SmManager::show_tables(Context* context) {
    std::fstream outfile;
    if (output_file_enabled.load()) {
        outfile.open("output.txt", std::ios::out | std::ios::app);
        outfile << "| Tables |\n";
    }
    RecordPrinter printer(1);
    printer.print_separator(context);
    printer.print_record({"Tables"}, context);
    printer.print_separator(context);
    for (auto &entry : db_.tabs_) {
        auto &tab = entry.second;
        printer.print_record({tab.name}, context);
        if (outfile.is_open()) {
            outfile << "| " << tab.name << " |\n";
        }
    }
    printer.print_separator(context);
    if (outfile.is_open()) {
        outfile.close();
    }
}

void SmManager::show_index(const std::string& tab_name, Context* context) {
    TabMeta &tab = db_.get_table(tab_name);
    std::fstream outfile;
    if (output_file_enabled.load()) {
        outfile.open("output.txt", std::ios::out | std::ios::app);
    }
    for (auto &index : tab.indexes) {
        std::string cols = "(";
        for (size_t i = 0; i < index.cols.size(); ++i) {
            if (i > 0) {
                cols += ",";
            }
            cols += index.cols[i].name;
        }
        cols += ")";
        RecordPrinter printer(3);
        printer.print_separator(context);
        printer.print_record({tab_name, "unique", cols}, context);
        printer.print_separator(context);
        if (outfile.is_open()) {
            outfile << "| " << tab_name << " | unique | " << cols << " |\n";
        }
    }
    if (outfile.is_open()) {
        outfile.close();
    }
}

void SmManager::create_static_checkpoint(LogManager *log_manager, TransactionManager *txn_manager,
                                         txn_id_t exclude_txn_id) {
    if (log_manager == nullptr) {
        throw RMDBError("Log manager is not initialized");
    }

    log_manager->flush_log_to_disk();
    int checkpoint_offset = disk_manager_->get_file_size(LOG_FILE_NAME);
    if (checkpoint_offset < 0) {
        checkpoint_offset = 0;
    }

    std::vector<txn_id_t> running_txns;
    if (txn_manager != nullptr) {
        running_txns = txn_manager->get_running_txn_ids(exclude_txn_id);
    }
    CheckpointLogRecord ckpt_log(running_txns);
    log_manager->add_log_to_buffer(&ckpt_log);
    log_manager->flush_log_to_disk();

    for (auto &entry : fhs_) {
        entry.second->FlushFileHdr();
        buffer_pool_manager_->flush_all_pages(entry.second->GetFd());
        disk_manager_->sync_file(entry.second->GetFd());
    }
    for (auto &entry : ihs_) {
        entry.second->FlushFileHdr();
        buffer_pool_manager_->flush_all_pages(entry.second->GetFd());
        disk_manager_->sync_file(entry.second->GetFd());
    }

    std::ofstream restart_file(RESTART_FILE_NAME, std::ios::binary | std::ios::trunc);
    restart_file.write(reinterpret_cast<const char *>(&checkpoint_offset), sizeof(int));
}

size_t SmManager::load_table_data(const std::string &file_name, const std::string &tab_name) {
    TabMeta &tab = db_.get_table(tab_name);
    auto fh = fhs_.at(tab_name).get();

    std::ifstream infile(file_name);
    if (!infile.is_open()) {
        throw FileNotFoundError(file_name);
    }

    std::string header_line;
    if (!std::getline(infile, header_line)) {
        return 0;
    }

    std::vector<std::string> headers = parse_csv_line(header_line);
    if (headers.size() != tab.cols.size()) {
        throw RMDBError("CSV header does not match table schema");
    }
    for (size_t i = 0; i < headers.size(); ++i) {
        if (headers[i] != tab.cols[i].name) {
            throw RMDBError("CSV header does not match table schema");
        }
    }

    size_t loaded_rows = 0;
    std::string line;
    while (std::getline(infile, line)) {
        if (line.empty()) {
            continue;
        }
        auto fields = parse_csv_line(line);
        if (fields.size() != tab.cols.size()) {
            throw RMDBError("CSV row does not match table schema");
        }

        RmRecord rec(fh->get_file_hdr().record_size);
        for (size_t i = 0; i < tab.cols.size(); ++i) {
            auto &col = tab.cols[i];
            const std::string &field = fields[i];
            char *dest = rec.data + col.offset;
            switch (col.type) {
                case TYPE_INT: {
                    int value = std::stoi(field);
                    memcpy(dest, &value, sizeof(int));
                    break;
                }
                case TYPE_FLOAT: {
                    float value = std::stof(field);
                    memcpy(dest, &value, sizeof(float));
                    break;
                }
                case TYPE_STRING: {
                    if (static_cast<int>(field.size()) > col.len) {
                        throw StringOverflowError();
                    }
                    memset(dest, 0, col.len);
                    memcpy(dest, field.data(), field.size());
                    break;
                }
                default:
                    throw RMDBError("Unsupported column type in load");
            }
        }

        Rid rid = fh->insert_record(rec.data, nullptr);
        for (auto &index : tab.indexes) {
            auto ix_name = ix_manager_->get_index_name(tab_name, index.cols);
            auto ih = ihs_.at(ix_name).get();
            auto key = build_index_key_for_record(index, rec);
            ih->insert_entry(key.get(), rid, nullptr);
        }
        loaded_rows++;
    }

    fh->FlushFileHdr();
    buffer_pool_manager_->flush_all_pages(fh->GetFd());
    disk_manager_->sync_file(fh->GetFd());
    return loaded_rows;
}

/**
 * @description: 显示表的元数据
 * @param {string&} tab_name 表名称
 * @param {Context*} context 
 */
void SmManager::desc_table(const std::string& tab_name, Context* context) {
    TabMeta &tab = db_.get_table(tab_name);

    std::vector<std::string> captions = {"Field", "Type", "Index"};
    RecordPrinter printer(captions.size());
    // Print header
    printer.print_separator(context);
    printer.print_record(captions, context);
    printer.print_separator(context);
    // Print fields
    for (auto &col : tab.cols) {
        std::vector<std::string> field_info = {col.name, coltype2str(col.type), col.index ? "YES" : "NO"};
        printer.print_record(field_info, context);
    }
    // Print footer
    printer.print_separator(context);
}

/**
 * @description: 创建表
 * @param {string&} tab_name 表的名称
 * @param {vector<ColDef>&} col_defs 表的字段
 * @param {Context*} context 
 */
void SmManager::create_table(const std::string& tab_name, const std::vector<ColDef>& col_defs, Context* context) {
    if (db_.is_table(tab_name)) {
        throw TableExistsError(tab_name);
    }
    // Create table meta
    int curr_offset = 0;
    TabMeta tab;
    tab.name = tab_name;
    for (auto &col_def : col_defs) {
        ColMeta col = {.tab_name = tab_name,
                       .name = col_def.name,
                       .type = col_def.type,
                       .len = col_def.len,
                       .offset = curr_offset,
                       .index = false};
        curr_offset += col_def.len;
        tab.cols.push_back(col);
    }
    // Create & open record file
    int record_size = curr_offset;  // record_size就是col meta所占的大小（表的元数据也是以记录的形式进行存储的）
    rm_manager_->create_file(tab_name, record_size);
    db_.tabs_[tab_name] = tab;
    // fhs_[tab_name] = rm_manager_->open_file(tab_name);
    fhs_.emplace(tab_name, rm_manager_->open_file(tab_name));

    flush_meta();
}

/**
 * @description: 删除表
 * @param {string&} tab_name 表的名称
 * @param {Context*} context
 */
void SmManager::drop_table(const std::string& tab_name, Context* context) {
    if (!db_.is_table(tab_name)) {
        throw TableNotFoundError(tab_name);
    }
    auto indexes = db_.get_table(tab_name).indexes;
    for (auto &index : indexes) {
        drop_index(tab_name, index.cols, context);
    }
    auto fh_it = fhs_.find(tab_name);
    if (fh_it != fhs_.end()) {
        rm_manager_->close_file(fh_it->second.get());
        fhs_.erase(fh_it);
    }
    rm_manager_->destroy_file(tab_name);
    db_.tabs_.erase(tab_name);
    flush_meta();
}

/**
 * @description: 创建索引
 * @param {string&} tab_name 表的名称
 * @param {vector<string>&} col_names 索引包含的字段名称
 * @param {Context*} context
 */
void SmManager::create_index(const std::string& tab_name, const std::vector<std::string>& col_names, Context* context,
                             const std::string &index_name) {
    TabMeta &tab = db_.get_table(tab_name);
    if (tab.is_index(col_names)) {
        throw IndexExistsError(tab_name, col_names);
    }
    std::vector<ColMeta> cols;
    int total_len = 0;
    for (auto &col_name : col_names) {
        auto col_it = tab.get_col(col_name);
        cols.push_back(*col_it);
        total_len += col_it->len;
    }
    ix_manager_->create_index(tab_name, cols);
    auto ix_name = ix_manager_->get_index_name(tab_name, cols);
    auto ih = ix_manager_->open_index(tab_name, cols);

    auto fh = fhs_.at(tab_name).get();
    for (RmScan scan(fh); !scan.is_end(); scan.next()) {
        auto rec = fh->get_record(scan.rid(), context);
        std::vector<Rid> existing;
        std::unique_ptr<char[]> key(new char[total_len]);
        int offset = 0;
        for (auto &col : cols) {
            memcpy(key.get() + offset, rec->data + col.offset, col.len);
            offset += col.len;
        }
        if (ih->get_value(key.get(), &existing, context ? context->txn_ : nullptr) && !existing.empty()) {
            ix_manager_->close_index(ih.get());
            ih.reset();
            ix_manager_->destroy_index(tab_name, cols);
            throw RMDBError("Duplicate key for unique index");
        }
        ih->insert_entry(key.get(), scan.rid(), context ? context->txn_ : nullptr);
    }

    IndexMeta meta;
    meta.tab_name = tab_name;
    meta.col_num = static_cast<int>(cols.size());
    meta.col_tot_len = total_len;
    meta.cols = cols;
    tab.indexes.push_back(meta);
    for (auto &col_name : col_names) {
        auto col_it = tab.get_col(col_name);
        col_it->index = true;
    }
    ihs_[ix_name] = std::move(ih);
    index_display_names_[ix_name] = make_index_display_name(tab_name, col_names, index_name);
    flush_meta();
}

/**
 * @description: 删除索引
 * @param {string&} tab_name 表名称
 * @param {vector<string>&} col_names 索引包含的字段名称
 * @param {Context*} context
 */
void SmManager::drop_index(const std::string& tab_name, const std::vector<std::string>& col_names, Context* context) {
    TabMeta &tab = db_.get_table(tab_name);
    auto index_it = tab.get_index_meta(col_names);
    auto cols = index_it->cols;
    drop_index(tab_name, cols, context);
}

/**
 * @description: 删除索引
 * @param {string&} tab_name 表名称
 * @param {vector<ColMeta>&} 索引包含的字段元数据
 * @param {Context*} context
 */
void SmManager::drop_index(const std::string& tab_name, const std::vector<ColMeta>& cols, Context* context) {
    TabMeta &tab = db_.get_table(tab_name);
    std::vector<std::string> col_names;
    for (auto &col : cols) {
        col_names.push_back(col.name);
    }
    auto index_it = tab.get_index_meta(col_names);
    auto ix_name = ix_manager_->get_index_name(tab_name, cols);
    auto ih_it = ihs_.find(ix_name);
    if (ih_it != ihs_.end()) {
        ix_manager_->close_index(ih_it->second.get());
        ihs_.erase(ih_it);
    }
    index_display_names_.erase(ix_name);
    ix_manager_->destroy_index(tab_name, cols);
    tab.indexes.erase(index_it);
    for (auto &col_name : col_names) {
        auto col_it = tab.get_col(col_name);
        bool still_indexed = false;
        for (auto &left_index : tab.indexes) {
            for (auto &index_col : left_index.cols) {
                if (index_col.name == col_name) {
                    still_indexed = true;
                    break;
                }
            }
            if (still_indexed) {
                break;
            }
        }
        col_it->index = still_indexed;
    }
    flush_meta();
}

std::string SmManager::get_index_display_name(const std::string &tab_name, const std::vector<std::string> &col_names) const {
    std::string physical_name = ix_manager_->get_index_name(tab_name, col_names);
    auto it = index_display_names_.find(physical_name);
    if (it != index_display_names_.end()) {
        return it->second;
    }
    return make_index_display_name(tab_name, col_names);
}
