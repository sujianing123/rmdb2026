/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "log_recovery.h"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <memory>

namespace {

std::string table_name_of(const InsertLogRecord *log) {
    return std::string(log->table_name_, log->table_name_size_);
}

std::string table_name_of(const DeleteLogRecord *log) {
    return std::string(log->table_name_, log->table_name_size_);
}

std::string table_name_of(const UpdateLogRecord *log) {
    return std::string(log->table_name_, log->table_name_size_);
}

bool rid_equal(const Rid &a, const Rid &b) {
    return a.page_no == b.page_no && a.slot_no == b.slot_no;
}

lsn_t get_page_lsn(SmManager *sm_manager, const std::string &tab_name, const Rid &rid) {
    if (sm_manager == nullptr) {
        return INVALID_LSN;
    }
    auto iter = sm_manager->fhs_.find(tab_name);
    if (iter == sm_manager->fhs_.end() || iter->second == nullptr) {
        return INVALID_LSN;
    }
    try {
        auto *bpm = sm_manager->get_bpm();
        auto *page = bpm->fetch_page(PageId{iter->second->GetFd(), rid.page_no});
        if (page == nullptr) {
            return INVALID_LSN;
        }
        lsn_t page_lsn = page->get_page_lsn();
        bpm->unpin_page(page->get_page_id(), false);
        return page_lsn;
    } catch (...) {
        return INVALID_LSN;
    }
}

bool should_redo_table_change(SmManager *sm_manager, const std::string &tab_name, const Rid &rid, lsn_t log_lsn) {
    lsn_t page_lsn = get_page_lsn(sm_manager, tab_name, rid);
    if (page_lsn == INVALID_LSN) {
        return true;
    }
    return page_lsn < log_lsn;
}

std::unique_ptr<RmRecord> try_get_record(RmFileHandle *fh, const Rid &rid) {
    try {
        return fh->get_record(rid, nullptr);
    } catch (...) {
        return nullptr;
    }
}

void put_record_recovery(RmFileHandle *fh, const Rid &rid, const char *data) {
    try {
        fh->insert_record(rid, const_cast<char *>(data));
        return;
    } catch (...) {
        fh->insert_record(const_cast<char *>(data), nullptr);
    }
}

std::unique_ptr<char[]> build_index_key(const IndexMeta &index, const RmRecord &record) {
    auto key = std::make_unique<char[]>(index.col_tot_len);
    int offset = 0;
    for (int i = 0; i < index.col_num; ++i) {
        memcpy(key.get() + offset, record.data + index.cols[i].offset, index.cols[i].len);
        offset += index.cols[i].len;
    }
    return key;
}

void remove_index_entries(SmManager *sm_manager, const std::string &tab_name, const TabMeta &tab, const RmRecord &record) {
    for (const auto &index : tab.indexes) {
        auto index_name = sm_manager->get_ix_manager()->get_index_name(tab_name, index.cols);
        auto ih = sm_manager->ihs_.at(index_name).get();
        auto key = build_index_key(index, record);
        ih->delete_entry(key.get(), nullptr);
    }
}

void ensure_index_entries(SmManager *sm_manager, const std::string &tab_name, const TabMeta &tab,
                          const RmRecord &record, const Rid &rid) {
    for (const auto &index : tab.indexes) {
        auto index_name = sm_manager->get_ix_manager()->get_index_name(tab_name, index.cols);
        auto ih = sm_manager->ihs_.at(index_name).get();
        auto key = build_index_key(index, record);
        std::vector<Rid> existing;
        bool found = ih->get_value(key.get(), &existing, nullptr);
        bool has_target = false;
        if (found) {
            for (const auto &r : existing) {
                if (rid_equal(r, rid)) {
                    has_target = true;
                    break;
                }
            }
        }
        if (!has_target) {
            try {
                ih->insert_entry(key.get(), rid, nullptr);
            } catch (...) {
                // Ignore duplicate-key conflicts during idempotent recovery replay.
            }
        }
    }
}

}  // namespace

/**
 * @description: analyze阶段，需要获得脏页表（DPT）和未完成的事务列表（ATT）
 */
void RecoveryManager::analyze() {
    parsed_logs_.clear();
    redo_txns_.clear();
    undo_txns_.clear();

    int file_size = disk_manager_->get_file_size(LOG_FILE_NAME);
    if (file_size <= 0) {
        analyze_start_offset_ = 0;
        return;
    }

    analyze_start_offset_ = load_checkpoint_lsn();
    if (analyze_start_offset_ < 0 || analyze_start_offset_ > file_size) {
        analyze_start_offset_ = 0;
    }

    int to_read = file_size - analyze_start_offset_;
    if (to_read <= 0) {
        return;
    }
    std::vector<char> data(to_read);
    int bytes_read = disk_manager_->read_log(data.data(), to_read, analyze_start_offset_);
    if (bytes_read <= 0) {
        return;
    }

    int offset = 0;
    bool first_log = true;
    while (offset + LOG_HEADER_SIZE <= bytes_read) {
        uint32_t log_len = *reinterpret_cast<const uint32_t *>(data.data() + offset + OFFSET_LOG_TOT_LEN);
        if (log_len < LOG_HEADER_SIZE || offset + static_cast<int>(log_len) > bytes_read) {
            break;
        }

        auto rec = parse_log_record(data.data() + offset);
        if (rec == nullptr) {
            break;
        }

        if (first_log && analyze_start_offset_ > 0 && rec->log_type_ == LogType::CHECKPOINT) {
            auto *ckpt = dynamic_cast<CheckpointLogRecord *>(rec.get());
            if (ckpt != nullptr) {
                undo_txns_.clear();
                redo_txns_.clear();
                for (auto txn_id : ckpt->active_txns_) {
                    undo_txns_.insert(txn_id);
                }
            }
        }

        switch (rec->log_type_) {
            case LogType::begin:
                undo_txns_.insert(rec->log_tid_);
                break;
            case LogType::commit:
                undo_txns_.erase(rec->log_tid_);
                redo_txns_.insert(rec->log_tid_);
                break;
            case LogType::ABORT:
                undo_txns_.insert(rec->log_tid_);
                break;
            default:
                break;
        }

        parsed_logs_.emplace_back(std::move(rec));
        offset += static_cast<int>(log_len);
        first_log = false;
    }
}

/**
 * @description: 重做所有未落盘的操作
 */
void RecoveryManager::redo() {
    for (auto &log : parsed_logs_) {
        if (redo_txns_.find(log->log_tid_) == redo_txns_.end()) {
            continue;
        }
        try {
            apply_redo(log.get());
        } catch (...) {
            // Keep recovery best-effort to avoid startup crash caused by a single malformed redo record.
        }
    }
}

/**
 * @description: 回滚未完成的事务
 */
void RecoveryManager::undo() {
    for (auto it = parsed_logs_.rbegin(); it != parsed_logs_.rend(); ++it) {
        auto *log = it->get();
        if (undo_txns_.find(log->log_tid_) == undo_txns_.end()) {
            continue;
        }
        try {
            apply_undo(log);
        } catch (...) {
            // Keep recovery best-effort to avoid startup crash caused by a single malformed undo record.
        }
    }
}

int RecoveryManager::load_checkpoint_lsn() const {
    std::ifstream ifs(RESTART_FILE_NAME, std::ios::binary);
    if (!ifs.is_open()) {
        return 0;
    }
    int ckpt_offset = 0;
    ifs.read(reinterpret_cast<char *>(&ckpt_offset), sizeof(int));
    if (!ifs.good() && !ifs.eof()) {
        return 0;
    }
    return std::max(0, ckpt_offset);
}

void RecoveryManager::persist_checkpoint_lsn(int lsn_offset) const {
    std::ofstream ofs(RESTART_FILE_NAME, std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char *>(&lsn_offset), sizeof(int));
}

std::unique_ptr<LogRecord> RecoveryManager::parse_log_record(const char *src) const {
    auto log_type = *reinterpret_cast<const LogType *>(src + OFFSET_LOG_TYPE);
    std::unique_ptr<LogRecord> rec;
    switch (log_type) {
        case LogType::begin:
            rec = std::make_unique<BeginLogRecord>();
            break;
        case LogType::commit:
            rec = std::make_unique<CommitLogRecord>();
            break;
        case LogType::ABORT:
            rec = std::make_unique<AbortLogRecord>();
            break;
        case LogType::INSERT:
            rec = std::make_unique<InsertLogRecord>();
            break;
        case LogType::DELETE:
            rec = std::make_unique<DeleteLogRecord>();
            break;
        case LogType::UPDATE:
            rec = std::make_unique<UpdateLogRecord>();
            break;
        case LogType::CHECKPOINT:
            rec = std::make_unique<CheckpointLogRecord>();
            break;
        default:
            return nullptr;
    }
    rec->deserialize(src);
    return rec;
}

void RecoveryManager::apply_redo(const LogRecord *log) {
    switch (log->log_type_) {
        case LogType::INSERT: {
            auto *ins = dynamic_cast<const InsertLogRecord *>(log);
            if (ins == nullptr) {
                return;
            }
            std::string tab_name = table_name_of(ins);
            auto fh = sm_manager_->fhs_.at(tab_name).get();
            if (should_redo_table_change(sm_manager_, tab_name, ins->rid_, ins->lsn_)) {
                auto rec = try_get_record(fh, ins->rid_);
                if (rec == nullptr) {
                    put_record_recovery(fh, ins->rid_, ins->insert_value_.data);
                } else if (rec->size != ins->insert_value_.size ||
                           memcmp(rec->data, ins->insert_value_.data, ins->insert_value_.size) != 0) {
                    fh->update_record(ins->rid_, ins->insert_value_.data, nullptr);
                }
                fh->set_page_lsn(ins->rid_, ins->lsn_);
            }
            auto &tab = sm_manager_->db_.get_table(tab_name);
            ensure_index_entries(sm_manager_, tab_name, tab, ins->insert_value_, ins->rid_);
            break;
        }
        case LogType::DELETE: {
            auto *del = dynamic_cast<const DeleteLogRecord *>(log);
            if (del == nullptr) {
                return;
            }
            std::string tab_name = table_name_of(del);
            auto fh = sm_manager_->fhs_.at(tab_name).get();
            auto &tab = sm_manager_->db_.get_table(tab_name);
            remove_index_entries(sm_manager_, tab_name, tab, del->delete_value_);
            if (should_redo_table_change(sm_manager_, tab_name, del->rid_, del->lsn_)) {
                auto rec = try_get_record(fh, del->rid_);
                if (rec != nullptr) {
                    fh->delete_record(del->rid_, nullptr);
                }
                fh->set_page_lsn(del->rid_, del->lsn_);
            }
            break;
        }
        case LogType::UPDATE: {
            auto *upd = dynamic_cast<const UpdateLogRecord *>(log);
            if (upd == nullptr) {
                return;
            }
            std::string tab_name = table_name_of(upd);
            auto fh = sm_manager_->fhs_.at(tab_name).get();
            auto &tab = sm_manager_->db_.get_table(tab_name);
            remove_index_entries(sm_manager_, tab_name, tab, upd->old_value_);
            if (should_redo_table_change(sm_manager_, tab_name, upd->rid_, upd->lsn_)) {
                auto rec = try_get_record(fh, upd->rid_);
                if (rec == nullptr) {
                    put_record_recovery(fh, upd->rid_, upd->new_value_.data);
                } else {
                    fh->update_record(upd->rid_, upd->new_value_.data, nullptr);
                }
                fh->set_page_lsn(upd->rid_, upd->lsn_);
            }
            ensure_index_entries(sm_manager_, tab_name, tab, upd->new_value_, upd->rid_);
            break;
        }
        default:
            break;
    }
}

void RecoveryManager::apply_undo(const LogRecord *log) {
    switch (log->log_type_) {
        case LogType::INSERT: {
            auto *ins = dynamic_cast<const InsertLogRecord *>(log);
            if (ins == nullptr) {
                return;
            }
            std::string tab_name = table_name_of(ins);
            auto fh = sm_manager_->fhs_.at(tab_name).get();
            auto &tab = sm_manager_->db_.get_table(tab_name);
            remove_index_entries(sm_manager_, tab_name, tab, ins->insert_value_);
            auto rec = try_get_record(fh, ins->rid_);
            if (rec != nullptr) {
                fh->delete_record(ins->rid_, nullptr);
            }
            break;
        }
        case LogType::DELETE: {
            auto *del = dynamic_cast<const DeleteLogRecord *>(log);
            if (del == nullptr) {
                return;
            }
            std::string tab_name = table_name_of(del);
            auto fh = sm_manager_->fhs_.at(tab_name).get();
            auto rec = try_get_record(fh, del->rid_);
            if (rec == nullptr) {
                put_record_recovery(fh, del->rid_, del->delete_value_.data);
            } else {
                fh->update_record(del->rid_, del->delete_value_.data, nullptr);
            }
            auto &tab = sm_manager_->db_.get_table(tab_name);
            ensure_index_entries(sm_manager_, tab_name, tab, del->delete_value_, del->rid_);
            break;
        }
        case LogType::UPDATE: {
            auto *upd = dynamic_cast<const UpdateLogRecord *>(log);
            if (upd == nullptr) {
                return;
            }
            std::string tab_name = table_name_of(upd);
            auto fh = sm_manager_->fhs_.at(tab_name).get();
            auto &tab = sm_manager_->db_.get_table(tab_name);
            remove_index_entries(sm_manager_, tab_name, tab, upd->new_value_);
            auto rec = try_get_record(fh, upd->rid_);
            if (rec == nullptr) {
                put_record_recovery(fh, upd->rid_, upd->old_value_.data);
            } else {
                fh->update_record(upd->rid_, upd->old_value_.data, nullptr);
            }
            ensure_index_entries(sm_manager_, tab_name, tab, upd->old_value_, upd->rid_);
            break;
        }
        default:
            break;
    }
}
