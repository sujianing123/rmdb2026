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

class DeleteExecutor : public AbstractExecutor {
   private:
    TabMeta tab_;                   // 表的元数据
    std::vector<Condition> conds_;  // delete的条件
    RmFileHandle *fh_;              // 表的数据文件句柄
    std::vector<Rid> rids_;         // 需要删除的记录的位置
    std::string tab_name_;          // 表名称
    SmManager *sm_manager_;

   public:
    DeleteExecutor(SmManager *sm_manager, const std::string &tab_name, std::vector<Condition> conds,
                   std::vector<Rid> rids, Context *context) {
        sm_manager_ = sm_manager;
        tab_name_ = tab_name;
        tab_ = sm_manager_->db_.get_table(tab_name);
        fh_ = sm_manager_->fhs_.at(tab_name).get();
        conds_ = conds;
        rids_ = rids;
        context_ = context;
    }

    std::unique_ptr<RmRecord> Next() override {
        for (auto &rid : rids_) {
            auto rec = fh_->get_record(rid, context_);
            if (context_ != nullptr && context_->txn_ != nullptr && context_->log_mgr_ != nullptr) {
                DeleteLogRecord log_record(context_->txn_->get_transaction_id(), *rec, rid, tab_name_);
                log_record.prev_lsn_ = context_->txn_->get_prev_lsn();
                lsn_t lsn = context_->log_mgr_->add_log_to_buffer(&log_record);
                context_->txn_->set_prev_lsn(lsn);
            }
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
                undo_log.tuple_test_ = new RmRecord(*rec);
                auto undo_link = context_->txn_->AppendUndoLog(std::move(undo_log));

                auto *write_record = new WriteRecord(WType::DELETE_TUPLE, tab_name_, rid, *rec);
                write_record->SetUndoLogIndex(undo_link.prev_log_idx_);
                context_->txn_->append_write_record(write_record);

                context_->txn_mgr_->SetVersionUndoLink(fh_->GetFd(), rid, undo_link);
                context_->txn_mgr_->SetTupleMeta(
                    fh_->GetFd(), rid,
                    TupleMeta{TXN_START_ID + context_->txn_->get_transaction_id(), true});
                continue;
            }
            if (context_ != nullptr && context_->txn_ != nullptr) {
                context_->txn_->append_write_record(new WriteRecord(WType::DELETE_TUPLE, tab_name_, rid, *rec));
            }
            for (auto &index : tab_.indexes) {
                auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index.cols)).get();
                std::unique_ptr<char[]> key(new char[index.col_tot_len]);
                int offset = 0;
                for (int i = 0; i < index.col_num; ++i) {
                    memcpy(key.get() + offset, rec->data + index.cols[i].offset, index.cols[i].len);
                    offset += index.cols[i].len;
                }
                ih->delete_entry(key.get(), context_->txn_);
            }
            fh_->delete_record(rid, context_);
        }
        return nullptr;
    }

    Rid &rid() override { return _abstract_rid; }
};
