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

class NestedLoopJoinExecutor : public AbstractExecutor {
   private:
    std::unique_ptr<AbstractExecutor> left_;    // 左儿子节点（需要join的表）
    std::unique_ptr<AbstractExecutor> right_;   // 右儿子节点（需要join的表）
    size_t len_;                                // join后获得的每条记录的长度
    std::vector<ColMeta> cols_;                 // join后获得的记录的字段

    std::vector<Condition> fed_conds_;          // join条件
    bool isend;
    std::vector<std::unique_ptr<RmRecord>> results_;
    size_t cursor_{0};

   public:
    NestedLoopJoinExecutor(std::unique_ptr<AbstractExecutor> left, std::unique_ptr<AbstractExecutor> right, 
                            std::vector<Condition> conds) {
        left_ = std::move(left);
        right_ = std::move(right);
        len_ = left_->tupleLen() + right_->tupleLen();
        cols_ = left_->cols();
        auto right_cols = right_->cols();
        for (auto &col : right_cols) {
            col.offset += left_->tupleLen();
        }

        cols_.insert(cols_.end(), right_cols.begin(), right_cols.end());
        isend = false;
        fed_conds_ = std::move(conds);

    }

    void beginTuple() override {
        results_.clear();
        cursor_ = 0;
        std::vector<std::unique_ptr<RmRecord>> left_records;
        left_->beginTuple();
        for (; !left_->is_end(); left_->nextTuple()) {
            auto left_rec = left_->Next();
            if (left_rec != nullptr) {
                left_records.push_back(std::move(left_rec));
            }
        }
        std::vector<std::unique_ptr<RmRecord>> right_records;
        right_->beginTuple();
        for (; !right_->is_end(); right_->nextTuple()) {
            auto right_rec = right_->Next();
            if (right_rec != nullptr) {
                right_records.push_back(std::move(right_rec));
            }
        }
        for (auto &left_rec : left_records) {
            auto right_begin = fed_conds_.empty() ? right_records.rbegin() : right_records.rbegin();
            auto right_end = fed_conds_.empty() ? right_records.rend() : right_records.rend();
            if (fed_conds_.empty()) {
                for (auto it = right_begin; it != right_end; ++it) {
                    auto &right_rec = *it;
                    auto joined = std::make_unique<RmRecord>(len_);
                    memcpy(joined->data, left_rec->data, left_->tupleLen());
                    memcpy(joined->data + left_->tupleLen(), right_rec->data, right_->tupleLen());
                    bool matched = true;
                    for (auto &cond : fed_conds_) {
                        if (!eval_condition(cond, cols_, *joined)) {
                            matched = false;
                            break;
                        }
                    }
                    if (matched) {
                        results_.push_back(std::move(joined));
                    }
                }
                continue;
            }
            for (auto &right_rec : right_records) {
                auto joined = std::make_unique<RmRecord>(len_);
                memcpy(joined->data, left_rec->data, left_->tupleLen());
                memcpy(joined->data + left_->tupleLen(), right_rec->data, right_->tupleLen());
                bool matched = true;
                for (auto &cond : fed_conds_) {
                    if (!eval_condition(cond, cols_, *joined)) {
                        matched = false;
                        break;
                    }
                }
                if (matched) {
                    results_.push_back(std::move(joined));
                }
            }
        }
        isend = results_.empty();
    }

    void nextTuple() override {
        cursor_++;
        isend = cursor_ >= results_.size();
    }

    std::unique_ptr<RmRecord> Next() override {
        if (isend || cursor_ >= results_.size()) {
            return nullptr;
        }
        return std::make_unique<RmRecord>(*results_[cursor_]);
    }

    bool is_end() const override { return isend; }

    size_t tupleLen() const override { return len_; }

    const std::vector<ColMeta> &cols() const override { return cols_; }

    Rid &rid() override { return _abstract_rid; }
};
