/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#pragma once
#include "execution_defs.h"
#include "execution_common.h"
#include "execution_manager.h"
#include "executor_abstract.h"
#include "index/ix.h"
#include "recovery/log_manager.h"
#include "system/sm.h"

class UpdateExecutor : public AbstractExecutor {
   private:
    TabMeta tab_;
    std::vector<Condition> conds_;
    RmFileHandle *fh_;
    std::vector<Rid> rids_;
    std::string tab_name_;
    std::vector<SetClause> set_clauses_;
    SmManager *sm_manager_;

   public:
    UpdateExecutor(SmManager *sm_manager, const std::string &tab_name, std::vector<SetClause> set_clauses,
                   std::vector<Condition> conds, std::vector<Rid> rids, Context *context) {
        sm_manager_ = sm_manager;
        tab_name_ = tab_name;
        set_clauses_ = set_clauses;
        tab_ = sm_manager_->db_.get_table(tab_name);
        fh_ = sm_manager_->fhs_.at(tab_name).get();
        conds_ = conds;
        rids_ = rids;
        context_ = context;
    }
    std::unique_ptr<RmRecord> Next() override {
        for (auto &rid : rids_) {
            auto old_rec = fh_->get_record(rid, context_);
            if (context_ != nullptr && context_->txn_ != nullptr &&
                context_->txn_mgr_ != nullptr &&
                context_->txn_mgr_->get_concurrency_mode() == ConcurrencyMode::MVCC) {
                auto tuple_meta = context_->txn_mgr_->GetTupleMeta(fh_->GetFd(), rid);
                if (IsWriteWriteConflict(tuple_meta.ts_, context_->txn_)) {
                    throw TransactionAbortException(context_->txn_->get_transaction_id(), AbortReason::DEADLOCK_PREVENTION);
                }
                auto prev_link = context_->txn_mgr_->GetVersionUndoLink(fh_->GetFd(), rid);
                UndoLog undo_log{};
                undo_log.is_deleted_ = tuple_meta.is_deleted_;
                undo_log.ts_ = tuple_meta.ts_;
                undo_log.prev_version_ = prev_link.has_value() ? *prev_link : UndoLink{};
                undo_log.tuple_test_ = new RmRecord(*old_rec);
                auto undo_link = context_->txn_->AppendUndoLog(std::move(undo_log));

                auto *write_record = new WriteRecord(WType::UPDATE_TUPLE, tab_name_, rid, *old_rec);
                write_record->SetUndoLogIndex(undo_link.prev_log_idx_);
                context_->txn_->append_write_record(write_record);
            } else if (context_ != nullptr && context_->txn_ != nullptr) {
                context_->txn_->append_write_record(new WriteRecord(WType::UPDATE_TUPLE, tab_name_, rid, *old_rec));
            }
            auto rec = std::make_unique<RmRecord>(*old_rec);
            for (auto &set_clause : set_clauses_) {
                auto col = tab_.get_col(set_clause.lhs.col_name);
                if (!set_clause.is_expr) {
                    Value value = set_clause.rhs;
                    value.init_raw(col->len);
                    memcpy(rec->data + col->offset, value.raw->data, col->len);
                    continue;
                }

                auto rhs_col = tab_.get_col(set_clause.rhs_col.col_name);
                if (col->type == TYPE_INT) {
                    int base = *reinterpret_cast<int *>(rec->data + rhs_col->offset);
                    int delta = set_clause.rhs.int_val;
                    int result = (set_clause.arith_op == ARITH_SUB) ? (base - delta) : (base + delta);
                    memcpy(rec->data + col->offset, &result, sizeof(int));
                } else if (col->type == TYPE_FLOAT) {
                    float base = *reinterpret_cast<float *>(rec->data + rhs_col->offset);
                    float delta = (set_clause.rhs.type == TYPE_FLOAT)
                                      ? set_clause.rhs.float_val
                                      : static_cast<float>(set_clause.rhs.int_val);
                    float result = (set_clause.arith_op == ARITH_SUB) ? (base - delta) : (base + delta);
                    memcpy(rec->data + col->offset, &result, sizeof(float));
                } else {
                    throw RMDBError("Arithmetic update only supports numeric columns");
                }
            }
            for (auto &index : tab_.indexes) {
                auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols)).get();
                std::unique_ptr<char[]> key(new char[index.col_tot_len]);
                int offset = 0;
                for (int i = 0; i < index.col_num; ++i) {
                    memcpy(key.get() + offset, rec->data + index.cols[i].offset, index.cols[i].len);
                    offset += index.cols[i].len;
                }
                std::vector<Rid> existing;
                if (ih->get_value(key.get(), &existing, context_->txn_)) {
                    for (auto &exist_rid : existing) {
                        if (exist_rid.page_no != rid.page_no || exist_rid.slot_no != rid.slot_no) {
                            throw RMDBError("Duplicate key for unique index");
                        }
                    }
                }
            }
            if (context_ != nullptr && context_->txn_ != nullptr && context_->log_mgr_ != nullptr) {
                UpdateLogRecord log_record(context_->txn_->get_transaction_id(), *old_rec, *rec, rid, tab_name_);
                log_record.prev_lsn_ = context_->txn_->get_prev_lsn();
                lsn_t lsn = context_->log_mgr_->add_log_to_buffer(&log_record);
                context_->txn_->set_prev_lsn(lsn);
            }
            for (auto &index : tab_.indexes) {
                auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols)).get();
                std::unique_ptr<char[]> key(new char[index.col_tot_len]);
                int offset = 0;
                for (int i = 0; i < index.col_num; ++i) {
                    memcpy(key.get() + offset, old_rec->data + index.cols[i].offset, index.cols[i].len);
                    offset += index.cols[i].len;
                }
                ih->delete_entry(key.get(), context_->txn_);
            }
            fh_->update_record(rid, rec->data, context_);
            if (context_ != nullptr && context_->txn_ != nullptr &&
                context_->txn_mgr_ != nullptr &&
                context_->txn_mgr_->get_concurrency_mode() == ConcurrencyMode::MVCC) {
                context_->txn_mgr_->SetTupleMeta(
                    fh_->GetFd(), rid,
                    TupleMeta{TXN_START_ID + context_->txn_->get_transaction_id(), false});
                auto last_write = context_->txn_->get_write_set()->back();
                if (last_write->GetWriteType() == WType::UPDATE_TUPLE && last_write->GetRid() == rid &&
                    last_write->GetUndoLogIndex() >= 0) {
                    context_->txn_mgr_->SetVersionUndoLink(
                        fh_->GetFd(), rid,
                        UndoLink{context_->txn_->get_transaction_id(), last_write->GetUndoLogIndex()});
                }
            }
            for (auto &index : tab_.indexes) {
                auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols)).get();
                std::unique_ptr<char[]> key(new char[index.col_tot_len]);
                int offset = 0;
                for (int i = 0; i < index.col_num; ++i) {
                    memcpy(key.get() + offset, rec->data + index.cols[i].offset, index.cols[i].len);
                    offset += index.cols[i].len;
                }
                ih->insert_entry(key.get(), rid, context_->txn_);
            }
        }
        return nullptr;
    }

    Rid &rid() override { return _abstract_rid; }
};
