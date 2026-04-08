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
#include "execution_manager.h"
#include "executor_abstract.h"
#include "index/ix.h"
#include "system/sm.h"

class IndexScanExecutor : public AbstractExecutor {
   private:
    std::string tab_name_;                      // 表名称
    TabMeta tab_;                               // 表的元数据
    std::vector<Condition> conds_;              // 扫描条件
    RmFileHandle *fh_;                          // 表的数据文件句柄
    std::vector<ColMeta> cols_;                 // 需要读取的字段
    size_t len_;                                // 选取出来的一条记录的长度
    std::vector<Condition> fed_conds_;          // 扫描条件，和conds_字段相同

    std::vector<std::string> index_col_names_;  // index scan涉及到的索引包含的字段
    IndexMeta index_meta_;                      // index scan涉及到的索引元数据

    Rid rid_;
    std::unique_ptr<RecScan> scan_;
    bool is_end_{true};
    std::unique_ptr<RmRecord> current_record_;

    SmManager *sm_manager_;

    void write_value_to_key(char *dest, const ColMeta &col, const Value &value) {
        Value tmp = value;
        if (tmp.raw == nullptr) {
            tmp.init_raw(col.len);
        }
        memcpy(dest, tmp.raw->data, col.len);
    }

    void fill_default_key(char *key, bool lower) {
        int offset = 0;
        for (auto &col : index_meta_.cols) {
            if (lower) {
                write_min_raw(key + offset, col.type, col.len);
            } else {
                write_max_raw(key + offset, col.type, col.len);
            }
            offset += col.len;
        }
    }

    void locate_tuple() {
        while (scan_ != nullptr && !scan_->is_end()) {
            rid_ = scan_->rid();
            if (rid_.page_no < RM_FIRST_RECORD_PAGE) {
                scan_->next();
                continue;
            }
            std::optional<RmRecord> visible;
            if (context_ != nullptr && context_->txn_mgr_ != nullptr &&
                context_->txn_mgr_->get_concurrency_mode() == ConcurrencyMode::MVCC) {
                visible = context_->txn_mgr_->GetVisibleRecord(fh_->GetFd(), rid_, fh_, context_->txn_);
            } else {
                visible = *fh_->get_record(rid_, context_);
            }
            if (!visible.has_value()) {
                scan_->next();
                continue;
            }
            bool matched = true;
            for (auto &cond : fed_conds_) {
                if (!eval_condition(cond, cols_, *visible)) {
                    matched = false;
                    break;
                }
            }
            if (matched) {
                current_record_ = std::make_unique<RmRecord>(*visible);
                is_end_ = false;
                return;
            }
            scan_->next();
        }
        current_record_.reset();
        is_end_ = true;
    }

   public:
    IndexScanExecutor(SmManager *sm_manager, std::string tab_name, std::vector<Condition> conds, std::vector<std::string> index_col_names,
                    Context *context) {
        sm_manager_ = sm_manager;
        context_ = context;
        tab_name_ = std::move(tab_name);
        tab_ = sm_manager_->db_.get_table(tab_name_);
        conds_ = std::move(conds);
        // index_no_ = index_no;
        index_col_names_ = index_col_names; 
        index_meta_ = *(tab_.get_index_meta_prefix(index_col_names_));
        fh_ = sm_manager_->fhs_.at(tab_name_).get();
        cols_ = tab_.cols;
        len_ = cols_.back().offset + cols_.back().len;
        std::map<CompOp, CompOp> swap_op = {
            {OP_EQ, OP_EQ}, {OP_NE, OP_NE}, {OP_LT, OP_GT}, {OP_GT, OP_LT}, {OP_LE, OP_GE}, {OP_GE, OP_LE},
        };

        for (auto &cond : conds_) {
            if (cond.lhs_col.tab_name != tab_name_) {
                // lhs is on other table, now rhs must be on this table
                assert(!cond.is_rhs_val && cond.rhs_col.tab_name == tab_name_);
                // swap lhs and rhs
                std::swap(cond.lhs_col, cond.rhs_col);
                cond.op = swap_op.at(cond.op);
            }
        }
        fed_conds_ = conds_;
    }

    void beginTuple() override {
        if (context_ != nullptr && context_->txn_mgr_ != nullptr &&
            context_->txn_mgr_->get_concurrency_mode() == ConcurrencyMode::MVCC) {
            scan_ = std::make_unique<RmScan>(fh_);
            locate_tuple();
            return;
        }
        auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(tab_name_, index_meta_.cols)).get();
        std::unique_ptr<char[]> lower_key(new char[index_meta_.col_tot_len]);
        std::unique_ptr<char[]> upper_key(new char[index_meta_.col_tot_len]);
        fill_default_key(lower_key.get(), true);
        fill_default_key(upper_key.get(), false);

        bool has_lower = false;
        bool has_upper = false;
        bool lower_open = false;
        bool upper_open = false;
        int offset = 0;
        for (auto &col : index_meta_.cols) {
            const Condition *eq_cond = nullptr;
            const Condition *lower_cond = nullptr;
            const Condition *upper_cond = nullptr;
            for (auto &cond : fed_conds_) {
                if (!cond.is_rhs_val || cond.lhs_col.tab_name != tab_name_ || cond.lhs_col.col_name != col.name) {
                    continue;
                }
                if (cond.op == OP_EQ) {
                    eq_cond = &cond;
                    break;
                } else if (cond.op == OP_GT || cond.op == OP_GE) {
                    if (lower_cond == nullptr || compare_raw_value(cond.rhs_val.raw->data, lower_cond->rhs_val.raw->data, col.type, col.len) > 0 ||
                        (compare_raw_value(cond.rhs_val.raw->data, lower_cond->rhs_val.raw->data, col.type, col.len) == 0 && cond.op == OP_GT)) {
                        lower_cond = &cond;
                    }
                } else if (cond.op == OP_LT || cond.op == OP_LE) {
                    if (upper_cond == nullptr || compare_raw_value(cond.rhs_val.raw->data, upper_cond->rhs_val.raw->data, col.type, col.len) < 0 ||
                        (compare_raw_value(cond.rhs_val.raw->data, upper_cond->rhs_val.raw->data, col.type, col.len) == 0 && cond.op == OP_LT)) {
                        upper_cond = &cond;
                    }
                }
            }

            if (eq_cond != nullptr) {
                write_value_to_key(lower_key.get() + offset, col, eq_cond->rhs_val);
                write_value_to_key(upper_key.get() + offset, col, eq_cond->rhs_val);
                has_lower = true;
                has_upper = true;
                offset += col.len;
                continue;
            }
            if (lower_cond != nullptr) {
                write_value_to_key(lower_key.get() + offset, col, lower_cond->rhs_val);
                has_lower = true;
                lower_open = lower_cond->op == OP_GT;
            }
            if (upper_cond != nullptr) {
                write_value_to_key(upper_key.get() + offset, col, upper_cond->rhs_val);
                has_upper = true;
                upper_open = upper_cond->op == OP_LT;
            }
            break;
        }

        Iid lower = has_lower ? (lower_open ? ih->upper_bound(lower_key.get()) : ih->lower_bound(lower_key.get())) : ih->leaf_begin();
        Iid upper = has_upper ? (upper_open ? ih->lower_bound(upper_key.get()) : ih->upper_bound(upper_key.get())) : ih->leaf_end();
        scan_ = std::make_unique<IxScan>(ih, lower, upper, sm_manager_->get_bpm());
        locate_tuple();
    }

    void nextTuple() override {
        if (scan_ == nullptr || scan_->is_end()) {
            is_end_ = true;
            return;
        }
        scan_->next();
        locate_tuple();
    }

    std::unique_ptr<RmRecord> Next() override {
        if (is_end_ || current_record_ == nullptr) {
            return nullptr;
        }
        return std::make_unique<RmRecord>(*current_record_);
    }

    bool is_end() const override { return is_end_; }

    size_t tupleLen() const override { return len_; }

    const std::vector<ColMeta> &cols() const override { return cols_; }

    Rid &rid() override { return rid_; }
};
