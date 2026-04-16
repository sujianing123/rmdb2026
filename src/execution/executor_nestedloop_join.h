#pragma once

#include <memory>
#include <utility>
#include <vector>

#include "execution_defs.h"
#include "execution_manager.h"
#include "executor_abstract.h"
#include "index/ix.h"
#include "system/sm.h"
#include "optimizer/plan.h"

class NestedLoopJoinExecutor : public AbstractExecutor {
   private:
    std::unique_ptr<AbstractExecutor> left_;
    std::unique_ptr<AbstractExecutor> right_;
    size_t len_;
    std::vector<ColMeta> cols_;
    std::vector<Condition> fed_conds_;
    JoinAlgo join_algo_;
    bool is_end_{true};
    bool left_scan_initialized_{false};

    std::unique_ptr<RmRecord> current_left_;
    std::unique_ptr<RmRecord> current_output_;
    bool right_scan_initialized_{false};

    std::vector<std::unique_ptr<RmRecord>> materialized_right_rows_;
    size_t materialized_right_pos_{0};

    SmManager *sm_manager_{nullptr};
    std::string inner_tab_name_;
    std::vector<Condition> inner_filter_conds_;
    std::vector<std::string> inner_index_cols_;
    IndexMeta inner_index_meta_;
    std::vector<Rid> index_candidate_rids_;
    size_t index_candidate_pos_{0};

    std::unique_ptr<RmRecord> make_joined_record(const RmRecord &left_rec, const RmRecord &right_rec) const {
        auto joined = std::make_unique<RmRecord>(len_);
        memcpy(joined->data, left_rec.data, left_->tupleLen());
        memcpy(joined->data + left_->tupleLen(), right_rec.data, right_->tupleLen());
        return joined;
    }

    bool fetch_next_left() {
        if (!left_scan_initialized_) {
            left_->beginTuple();
            left_scan_initialized_ = true;
        } else {
            left_->nextTuple();
        }
        if (left_->is_end()) {
            current_left_.reset();
            return false;
        }
        current_left_ = left_->Next();
        return current_left_ != nullptr;
    }

    bool matches_join(const RmRecord &left_rec, const RmRecord &right_rec) const {
        auto joined = make_joined_record(left_rec, right_rec);
        for (auto &cond : fed_conds_) {
            if (!eval_condition(cond, cols_, *joined)) {
                return false;
            }
        }
        return true;
    }

    bool matches_inner_filters(const RmRecord &right_rec) const {
        for (auto &cond : inner_filter_conds_) {
            if (!eval_condition(cond, right_->cols(), right_rec)) {
                return false;
            }
        }
        return true;
    }

    void materialize_right_rows() {
        materialized_right_rows_.clear();
        right_->beginTuple();
        while (!right_->is_end()) {
            auto rec = right_->Next();
            if (rec != nullptr) {
                materialized_right_rows_.push_back(std::move(rec));
            }
            right_->nextTuple();
        }
    }

    bool load_index_candidates_for_current_left() {
        index_candidate_rids_.clear();
        index_candidate_pos_ = 0;
        if (current_left_ == nullptr || sm_manager_ == nullptr || inner_tab_name_.empty() || inner_index_cols_.empty()) {
            return false;
        }

        auto ih = sm_manager_->ihs_.at(sm_manager_->get_ix_manager()->get_index_name(inner_tab_name_, inner_index_meta_.cols)).get();
        std::unique_ptr<char[]> lower_key(new char[inner_index_meta_.col_tot_len]);
        std::unique_ptr<char[]> upper_key(new char[inner_index_meta_.col_tot_len]);
        fill_default_key(lower_key.get(), true);
        fill_default_key(upper_key.get(), false);

        int offset = 0;
        for (size_t i = 0; i < inner_index_cols_.size(); ++i) {
            const auto &inner_col_name = inner_index_cols_[i];
            const Condition *matched_cond = nullptr;
            bool inner_on_lhs = true;
            for (auto &cond : fed_conds_) {
                if (cond.is_rhs_val || cond.op != OP_EQ) {
                    continue;
                }
                if (cond.lhs_col.tab_name == inner_tab_name_ && cond.lhs_col.col_name == inner_col_name) {
                    matched_cond = &cond;
                    inner_on_lhs = true;
                    break;
                }
                if (cond.rhs_col.tab_name == inner_tab_name_ && cond.rhs_col.col_name == inner_col_name) {
                    matched_cond = &cond;
                    inner_on_lhs = false;
                    break;
                }
            }
            if (matched_cond == nullptr) {
                break;
            }
            TabCol outer_col = inner_on_lhs ? matched_cond->rhs_col : matched_cond->lhs_col;
            const ColMeta *outer_meta = find_col_meta(left_->cols(), outer_col);
            auto inner_meta = std::find_if(inner_index_meta_.cols.begin(), inner_index_meta_.cols.end(),
                                           [&](const ColMeta &col) { return col.name == inner_col_name; });
            if (outer_meta == nullptr || inner_meta == inner_index_meta_.cols.end()) {
                return false;
            }
            memcpy(lower_key.get() + offset, current_left_->data + outer_meta->offset, inner_meta->len);
            memcpy(upper_key.get() + offset, current_left_->data + outer_meta->offset, inner_meta->len);
            offset += inner_meta->len;
        }

        Iid lower = ih->lower_bound(lower_key.get());
        Iid upper = ih->upper_bound(upper_key.get());
        IxScan scan(ih, lower, upper, sm_manager_->get_bpm());
        while (!scan.is_end()) {
            index_candidate_rids_.push_back(scan.rid());
            scan.next();
        }
        return true;
    }

    std::optional<RmRecord> get_visible_inner_record(const Rid &rid) {
        auto fh = sm_manager_->fhs_.at(inner_tab_name_).get();
        if (context_ != nullptr && context_->txn_mgr_ != nullptr &&
            context_->txn_mgr_->get_concurrency_mode() == ConcurrencyMode::MVCC) {
            return context_->txn_mgr_->GetVisibleRecord(fh->GetFd(), rid, fh, context_->txn_);
        }
        return *fh->get_record(rid, context_);
    }

    void fill_default_key(char *key, bool lower) {
        int offset = 0;
        for (auto &col : inner_index_meta_.cols) {
            if (lower) {
                write_min_raw(key + offset, col.type, col.len);
            } else {
                write_max_raw(key + offset, col.type, col.len);
            }
            offset += col.len;
        }
    }

    void advance_basic() {
        while (true) {
            if (current_left_ == nullptr) {
                if (!fetch_next_left()) {
                    is_end_ = true;
                    current_output_.reset();
                    return;
                }
                right_->beginTuple();
                right_scan_initialized_ = true;
            }

            while (right_scan_initialized_ && !right_->is_end()) {
                auto right_rec = right_->Next();
                right_->nextTuple();
                if (right_rec == nullptr) {
                    continue;
                }
                if (matches_join(*current_left_, *right_rec)) {
                    current_output_ = make_joined_record(*current_left_, *right_rec);
                    is_end_ = false;
                    return;
                }
            }

            current_left_.reset();
            right_scan_initialized_ = false;
        }
    }

    void advance_materialized() {
        while (true) {
            if (current_left_ == nullptr && !fetch_next_left()) {
                is_end_ = true;
                current_output_.reset();
                return;
            }
            while (materialized_right_pos_ < materialized_right_rows_.size()) {
                auto &right_rec = materialized_right_rows_[materialized_right_pos_++];
                if (matches_join(*current_left_, *right_rec)) {
                    current_output_ = make_joined_record(*current_left_, *right_rec);
                    is_end_ = false;
                    return;
                }
            }
            current_left_.reset();
            materialized_right_pos_ = 0;
        }
    }

    void advance_index() {
        while (true) {
            if (current_left_ == nullptr) {
                if (!fetch_next_left()) {
                    is_end_ = true;
                    current_output_.reset();
                    return;
                }
                load_index_candidates_for_current_left();
            }

            while (index_candidate_pos_ < index_candidate_rids_.size()) {
                auto rid = index_candidate_rids_[index_candidate_pos_++];
                auto visible = get_visible_inner_record(rid);
                if (!visible.has_value()) {
                    continue;
                }
                if (!matches_inner_filters(*visible)) {
                    continue;
                }
                if (matches_join(*current_left_, *visible)) {
                    current_output_ = make_joined_record(*current_left_, *visible);
                    is_end_ = false;
                    return;
                }
            }

            current_left_.reset();
            index_candidate_rids_.clear();
            index_candidate_pos_ = 0;
        }
    }

   public:
    NestedLoopJoinExecutor(std::unique_ptr<AbstractExecutor> left, std::unique_ptr<AbstractExecutor> right,
                           std::vector<Condition> conds, JoinAlgo join_algo = JoinAlgo::MATERIALIZED_NLJ,
                           SmManager *sm_manager = nullptr, Context *context = nullptr,
                           std::string inner_tab_name = "", std::vector<Condition> inner_filter_conds = {},
                           std::vector<std::string> inner_index_cols = {}) {
        left_ = std::move(left);
        right_ = std::move(right);
        len_ = left_->tupleLen() + right_->tupleLen();
        cols_ = left_->cols();
        auto right_cols = right_->cols();
        for (auto &col : right_cols) {
            col.offset += left_->tupleLen();
        }
        cols_.insert(cols_.end(), right_cols.begin(), right_cols.end());
        fed_conds_ = std::move(conds);
        join_algo_ = join_algo;
        sm_manager_ = sm_manager;
        context_ = context;
        inner_tab_name_ = std::move(inner_tab_name);
        inner_filter_conds_ = std::move(inner_filter_conds);
        inner_index_cols_ = std::move(inner_index_cols);
        if (join_algo_ == JoinAlgo::INDEX_NLJ && sm_manager_ != nullptr && !inner_tab_name_.empty() &&
            !inner_index_cols_.empty()) {
            inner_index_meta_ = *(sm_manager_->db_.get_table(inner_tab_name_).get_index_meta_prefix(inner_index_cols_));
        }
    }

    void beginTuple() override {
        is_end_ = false;
        left_scan_initialized_ = false;
        current_left_.reset();
        current_output_.reset();
        right_scan_initialized_ = false;
        materialized_right_pos_ = 0;
        index_candidate_rids_.clear();
        index_candidate_pos_ = 0;
        if (join_algo_ == JoinAlgo::MATERIALIZED_NLJ) {
            materialize_right_rows();
            advance_materialized();
        } else if (join_algo_ == JoinAlgo::INDEX_NLJ) {
            advance_index();
        } else {
            advance_basic();
        }
    }

    void nextTuple() override {
        if (is_end_) {
            return;
        }
        current_output_.reset();
        if (join_algo_ == JoinAlgo::MATERIALIZED_NLJ) {
            advance_materialized();
        } else if (join_algo_ == JoinAlgo::INDEX_NLJ) {
            advance_index();
        } else {
            advance_basic();
        }
    }

    std::unique_ptr<RmRecord> Next() override {
        if (is_end_ || current_output_ == nullptr) {
            return nullptr;
        }
        return std::make_unique<RmRecord>(*current_output_);
    }

    bool is_end() const override { return is_end_; }

    size_t tupleLen() const override { return len_; }

    const std::vector<ColMeta> &cols() const override { return cols_; }

    Rid &rid() override { return _abstract_rid; }
};
