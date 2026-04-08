/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "transaction_manager.h"
#include "record/rm_file_handle.h"
#include "system/sm_manager.h"
#include <memory>

namespace {

bool is_temp_ts(timestamp_t ts) {
    return ts >= TXN_START_ID;
}

txn_id_t temp_ts_to_txn_id(timestamp_t ts) {
    return ts - TXN_START_ID;
}

timestamp_t txn_id_to_temp_ts(txn_id_t txn_id) {
    return TXN_START_ID + txn_id;
}

bool is_version_visible_to_txn(const TupleMeta &meta, Transaction *txn) {
    if (txn == nullptr) {
        return !meta.is_deleted_;
    }
    if (is_temp_ts(meta.ts_)) {
        return temp_ts_to_txn_id(meta.ts_) == txn->get_transaction_id();
    }
    return meta.ts_ <= txn->get_read_ts();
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

void remove_index_entries(SmManager *sm_manager, const std::string &tab_name, const TabMeta &tab, const RmRecord &record,
                          Transaction *txn) {
    for (const auto &index : tab.indexes) {
        auto index_name = sm_manager->get_ix_manager()->get_index_name(tab_name, index.cols);
        auto ih = sm_manager->ihs_.at(index_name).get();
        auto key = build_index_key(index, record);
        ih->delete_entry(key.get(), txn);
    }
}

void insert_index_entries(SmManager *sm_manager, const std::string &tab_name, const TabMeta &tab, const RmRecord &record,
                          const Rid &rid, Transaction *txn) {
    for (const auto &index : tab.indexes) {
        auto index_name = sm_manager->get_ix_manager()->get_index_name(tab_name, index.cols);
        auto ih = sm_manager->ihs_.at(index_name).get();
        auto key = build_index_key(index, record);
        ih->insert_entry(key.get(), rid, txn);
    }
}

void clear_write_set(Transaction *txn) {
    if (txn == nullptr) {
        return;
    }
    auto write_set = txn->get_write_set();
    for (auto *record : *write_set) {
        delete record;
    }
    write_set->clear();
}

void append_txn_log(Transaction *txn, LogManager *log_manager, std::unique_ptr<LogRecord> log_record, bool flush_now) {
    if (txn == nullptr || log_manager == nullptr || log_record == nullptr) {
        return;
    }
    log_record->prev_lsn_ = txn->get_prev_lsn();
    lsn_t lsn = log_manager->add_log_to_buffer(log_record.get());
    txn->set_prev_lsn(lsn);
    if (flush_now) {
        log_manager->flush_log_to_disk();
    }
}

}  // namespace

std::unordered_map<txn_id_t, Transaction *> TransactionManager::txn_map = {};

/**
 * @description: 事务的开始方法
 * @return {Transaction*} 开始事务的指针
 * @param {Transaction*} txn 事务指针，空指针代表需要创建新事务，否则开始已有事务
 * @param {LogManager*} log_manager 日志管理器指针
 */
Transaction * TransactionManager::begin(Transaction* txn, LogManager* log_manager) {
    std::unique_lock<std::mutex> lock(latch_);

    if (txn == nullptr) {
        auto txn_id = next_txn_id_.fetch_add(1);
        txn = new Transaction(txn_id);
    }

    txn->set_state(TransactionState::DEFAULT);
    txn->set_prev_lsn(INVALID_LSN);
    txn->set_start_ts(next_timestamp_.fetch_add(1));
    if (concurrency_mode_ == ConcurrencyMode::MVCC) {
        txn->set_read_ts(last_commit_ts_.load());
        txn->set_commit_ts(INVALID_TS);
    }
    TransactionManager::txn_map[txn->get_transaction_id()] = txn;

    append_txn_log(txn, log_manager, std::make_unique<BeginLogRecord>(txn->get_transaction_id()), false);

    return txn;
}

/**
 * @description: 事务的提交方法
 * @param {Transaction*} txn 需要提交的事务
 * @param {LogManager*} log_manager 日志管理器指针
 */
void TransactionManager::commit(Transaction* txn, LogManager* log_manager) {
    if (txn == nullptr) {
        return;
    }

    if (concurrency_mode_ == ConcurrencyMode::MVCC) {
        timestamp_t commit_ts = last_commit_ts_.fetch_add(1) + 1;
        txn->set_commit_ts(commit_ts);
        auto write_set = txn->get_write_set();
        for (auto *write_record : *write_set) {
            auto fh = sm_manager_->fhs_.at(write_record->GetTableName()).get();
            TupleMeta meta = GetTupleMeta(fh->GetFd(), write_record->GetRid());
            if (is_temp_ts(meta.ts_) && temp_ts_to_txn_id(meta.ts_) == txn->get_transaction_id()) {
                meta.ts_ = commit_ts;
                SetTupleMeta(fh->GetFd(), write_record->GetRid(), meta);
            }
            if (write_record->GetWriteType() == WType::DELETE_TUPLE) {
                auto &tab = sm_manager_->db_.get_table(write_record->GetTableName());
                remove_index_entries(sm_manager_, write_record->GetTableName(), tab, write_record->GetRecord(), txn);
            }
        }
    }

    append_txn_log(txn, log_manager, std::make_unique<CommitLogRecord>(txn->get_transaction_id()), false);

    if (lock_manager_ != nullptr) {
        auto lock_set = txn->get_lock_set();
        for (const auto &lock_data_id : *lock_set) {
            lock_manager_->unlock(txn, lock_data_id);
        }
        lock_set->clear();
    }

    clear_write_set(txn);
    txn->get_index_latch_page_set()->clear();
    txn->get_index_deleted_page_set()->clear();

    if (log_manager != nullptr && force_log_flush_on_commit.load()) {
        log_manager->flush_log_to_disk();
    }

    txn->set_state(TransactionState::COMMITTED);
}

/**
 * @description: 事务的终止（回滚）方法
 * @param {Transaction *} txn 需要回滚的事务
 * @param {LogManager} *log_manager 日志管理器指针
 */
void TransactionManager::abort(Transaction * txn, LogManager *log_manager) {
    if (txn == nullptr) {
        return;
    }

    auto write_set = txn->get_write_set();
    for (auto it = write_set->rbegin(); it != write_set->rend(); ++it) {
        auto *write_record = *it;
        auto &tab_name = write_record->GetTableName();
        auto &tab = sm_manager_->db_.get_table(tab_name);
        auto fh = sm_manager_->fhs_.at(tab_name).get();
        auto rid = write_record->GetRid();

        switch (write_record->GetWriteType()) {
            case WType::INSERT_TUPLE: {
                auto rec = fh->get_record(rid, nullptr);
                remove_index_entries(sm_manager_, tab_name, tab, *rec, txn);
                fh->delete_record(rid, nullptr);
                if (concurrency_mode_ == ConcurrencyMode::MVCC) {
                    RemoveTupleMeta(fh->GetFd(), rid);
                    SetVersionUndoLink(fh->GetFd(), rid, std::nullopt);
                }
                break;
            }
            case WType::DELETE_TUPLE: {
                auto &old_record = write_record->GetRecord();
                if (concurrency_mode_ == ConcurrencyMode::MVCC && write_record->GetUndoLogIndex() >= 0) {
                    auto undo_log = txn->GetUndoLog(write_record->GetUndoLogIndex());
                    fh->insert_record(rid, old_record.data);
                    SetTupleMeta(fh->GetFd(), rid, TupleMeta{undo_log.ts_, undo_log.is_deleted_});
                    SetVersionUndoLink(fh->GetFd(), rid,
                                       undo_log.prev_version_.IsValid() ? std::optional<UndoLink>(undo_log.prev_version_)
                                                                        : std::nullopt);
                } else {
                    fh->insert_record(rid, old_record.data);
                    insert_index_entries(sm_manager_, tab_name, tab, old_record, rid, txn);
                }
                break;
            }
            case WType::UPDATE_TUPLE: {
                auto current_record = fh->get_record(rid, nullptr);
                remove_index_entries(sm_manager_, tab_name, tab, *current_record, txn);
                auto &old_record = write_record->GetRecord();
                fh->update_record(rid, old_record.data, nullptr);
                insert_index_entries(sm_manager_, tab_name, tab, old_record, rid, txn);
                if (concurrency_mode_ == ConcurrencyMode::MVCC && write_record->GetUndoLogIndex() >= 0) {
                    auto undo_log = txn->GetUndoLog(write_record->GetUndoLogIndex());
                    SetTupleMeta(fh->GetFd(), rid, TupleMeta{undo_log.ts_, undo_log.is_deleted_});
                    SetVersionUndoLink(fh->GetFd(), rid,
                                       undo_log.prev_version_.IsValid() ? std::optional<UndoLink>(undo_log.prev_version_)
                                                                        : std::nullopt);
                }
                break;
            }
            default:
                break;
        }
    }

    append_txn_log(txn, log_manager, std::make_unique<AbortLogRecord>(txn->get_transaction_id()), false);

    if (lock_manager_ != nullptr) {
        auto lock_set = txn->get_lock_set();
        for (const auto &lock_data_id : *lock_set) {
            lock_manager_->unlock(txn, lock_data_id);
        }
        lock_set->clear();
    }

    clear_write_set(txn);
    txn->get_index_latch_page_set()->clear();
    txn->get_index_deleted_page_set()->clear();

    if (log_manager != nullptr && force_log_flush_on_commit.load()) {
        log_manager->flush_log_to_disk();
    }

    txn->set_state(TransactionState::ABORTED);
}

TupleMeta TransactionManager::GetTupleMeta(int fd, const Rid &rid) {
    std::scoped_lock<std::mutex> lock(mvcc_latch_);
    auto key = make_tuple_key(fd, rid);
    auto it = tuple_meta_map_.find(key);
    if (it == tuple_meta_map_.end()) {
        return TupleMeta{0, false};
    }
    return it->second;
}

void TransactionManager::SetTupleMeta(int fd, const Rid &rid, const TupleMeta &meta) {
    std::scoped_lock<std::mutex> lock(mvcc_latch_);
    tuple_meta_map_[make_tuple_key(fd, rid)] = meta;
}

void TransactionManager::RemoveTupleMeta(int fd, const Rid &rid) {
    std::scoped_lock<std::mutex> lock(mvcc_latch_);
    tuple_meta_map_.erase(make_tuple_key(fd, rid));
}

std::optional<UndoLink> TransactionManager::GetVersionUndoLink(int fd, const Rid &rid) {
    std::scoped_lock<std::mutex> lock(mvcc_latch_);
    auto it = version_link_map_.find(make_tuple_key(fd, rid));
    if (it == version_link_map_.end()) {
        return std::nullopt;
    }
    return it->second;
}

void TransactionManager::SetVersionUndoLink(int fd, const Rid &rid, std::optional<UndoLink> undo_link) {
    std::scoped_lock<std::mutex> lock(mvcc_latch_);
    auto key = make_tuple_key(fd, rid);
    if (undo_link.has_value()) {
        version_link_map_[key] = *undo_link;
    } else {
        version_link_map_.erase(key);
    }
}

std::optional<RmRecord> TransactionManager::GetVisibleRecord(int fd, const Rid &rid, RmFileHandle *fh, Transaction *txn) {
    if (fh == nullptr || !fh->is_record(rid)) {
        return std::nullopt;
    }

    auto base_tuple = fh->get_record(rid, nullptr);
    TupleMeta meta = GetTupleMeta(fd, rid);
    if (is_version_visible_to_txn(meta, txn)) {
        if (meta.is_deleted_) {
            return std::nullopt;
        }
        return *base_tuple;
    }

    auto undo_link = GetVersionUndoLink(fd, rid);
    while (undo_link.has_value()) {
        auto undo_log_opt = GetUndoLogOptional(*undo_link);
        if (!undo_log_opt.has_value()) {
            break;
        }
        auto &undo_log = *undo_log_opt;
        TupleMeta undo_meta{undo_log.ts_, undo_log.is_deleted_};
        if (is_version_visible_to_txn(undo_meta, txn)) {
            if (undo_meta.is_deleted_ || undo_log.tuple_test_ == nullptr) {
                return std::nullopt;
            }
            return *undo_log.tuple_test_;
        }
        undo_link = undo_log.prev_version_.IsValid() ? std::optional<UndoLink>(undo_log.prev_version_) : std::nullopt;
    }

    return std::nullopt;
}

bool TransactionManager::UpdateUndoLink(Rid rid, std::optional<UndoLink> prev_link,
                                        std::function<bool(std::optional<UndoLink>)> &&check) {
    auto current = GetUndoLink(rid);
    if (check != nullptr && !check(current)) {
        return false;
    }
    if (prev_link.has_value()) {
        UpdateVersionLink(rid, VersionUndoLink::FromOptionalUndoLink(prev_link), nullptr);
    } else {
        UpdateVersionLink(rid, std::nullopt, nullptr);
    }
    return true;
}

bool TransactionManager::UpdateVersionLink(Rid rid, std::optional<VersionUndoLink> prev_version,
                                           std::function<bool(std::optional<VersionUndoLink>)> &&check) {
    std::unique_lock<std::shared_mutex> global_lock(version_info_mutex_);
    auto &page_info = version_info_[rid.page_no];
    if (page_info == nullptr) {
        page_info = std::make_shared<PageVersionInfo>();
    }
    std::scoped_lock<std::shared_mutex> page_lock(page_info->mutex_);
    auto it = page_info->prev_version_.find(rid.slot_no);
    std::optional<VersionUndoLink> current = (it == page_info->prev_version_.end()) ? std::nullopt : std::optional<VersionUndoLink>(it->second);
    if (check != nullptr && !check(current)) {
        return false;
    }
    if (prev_version.has_value()) {
        page_info->prev_version_[rid.slot_no] = *prev_version;
    } else if (it != page_info->prev_version_.end()) {
        page_info->prev_version_.erase(it);
    }
    return true;
}

std::optional<UndoLink> TransactionManager::GetUndoLink(Rid rid) {
    auto version_link = GetVersionLink(rid);
    if (!version_link.has_value()) {
        return std::nullopt;
    }
    return version_link->prev_;
}

std::optional<VersionUndoLink> TransactionManager::GetVersionLink(Rid rid) {
    std::shared_lock<std::shared_mutex> global_lock(version_info_mutex_);
    auto page_it = version_info_.find(rid.page_no);
    if (page_it == version_info_.end() || page_it->second == nullptr) {
        return std::nullopt;
    }
    auto page_info = page_it->second;
    std::shared_lock<std::shared_mutex> page_lock(page_info->mutex_);
    auto it = page_info->prev_version_.find(rid.slot_no);
    if (it == page_info->prev_version_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<UndoLog> TransactionManager::GetUndoLogOptional(UndoLink link) {
    std::unique_lock<std::mutex> lock(latch_);
    auto it = TransactionManager::txn_map.find(link.prev_txn_);
    Transaction *txn = (it == TransactionManager::txn_map.end()) ? nullptr : it->second;
    lock.unlock();
    if (txn == nullptr) {
        return std::nullopt;
    }
    if (link.prev_log_idx_ < 0 || static_cast<size_t>(link.prev_log_idx_) >= txn->GetUndoLogNum()) {
        return std::nullopt;
    }
    return txn->GetUndoLog(link.prev_log_idx_);
}

UndoLog TransactionManager::GetUndoLog(UndoLink link) {
    auto undo = GetUndoLogOptional(link);
    if (!undo.has_value()) {
        throw InternalError("Undo log not found");
    }
    return *undo;
}

timestamp_t TransactionManager::GetWatermark() {
    return last_commit_ts_.load();
}

void TransactionManager::GarbageCollection() {
}
