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

#include "defs.h"
#include "errors.h"
#include "common/common.h"
#include "record/rm_defs.h"
#include "system/sm_meta.h"
#include <limits>

inline int compare_raw_value(const char *lhs, const char *rhs, ColType type, int len) {
    switch (type) {
        case TYPE_INT: {
            int l = *reinterpret_cast<const int *>(lhs);
            int r = *reinterpret_cast<const int *>(rhs);
            return (l > r) - (l < r);
        }
        case TYPE_FLOAT: {
            float l = *reinterpret_cast<const float *>(lhs);
            float r = *reinterpret_cast<const float *>(rhs);
            return (l > r) - (l < r);
        }
        case TYPE_STRING: {
            return strncmp(lhs, rhs, len);
        }
    }
    return 0;
}

inline bool compare_result(int cmp, CompOp op) {
    switch (op) {
        case OP_EQ:
            return cmp == 0;
        case OP_NE:
            return cmp != 0;
        case OP_LT:
            return cmp < 0;
        case OP_GT:
            return cmp > 0;
        case OP_LE:
            return cmp <= 0;
        case OP_GE:
            return cmp >= 0;
    }
    return false;
}

inline const ColMeta *find_col_meta(const std::vector<ColMeta> &cols, const TabCol &target) {
    for (const auto &col : cols) {
        if (col.tab_name == target.tab_name && col.name == target.col_name) {
            return &col;
        }
    }
    return nullptr;
}

inline bool eval_condition(const Condition &cond, const std::vector<ColMeta> &cols, const RmRecord &rec) {
    const ColMeta *lhs_col = find_col_meta(cols, cond.lhs_col);
    if (lhs_col == nullptr) {
        throw ColumnNotFoundError(cond.lhs_col.tab_name + "." + cond.lhs_col.col_name);
    }
    const char *lhs = rec.data + lhs_col->offset;

    const char *rhs = nullptr;
    int rhs_len = lhs_col->len;
    if (cond.is_rhs_val) {
        rhs = cond.rhs_val.raw->data;
    } else {
        const ColMeta *rhs_col = find_col_meta(cols, cond.rhs_col);
        if (rhs_col == nullptr) {
            throw ColumnNotFoundError(cond.rhs_col.tab_name + "." + cond.rhs_col.col_name);
        }
        rhs = rec.data + rhs_col->offset;
        rhs_len = rhs_col->len;
    }

    int cmp = compare_raw_value(lhs, rhs, lhs_col->type, std::min(lhs_col->len, rhs_len));
    return compare_result(cmp, cond.op);
}

inline void write_min_raw(char *dest, ColType type, int len) {
    if (type == TYPE_INT) {
        int v = std::numeric_limits<int>::min();
        memcpy(dest, &v, sizeof(int));
    } else if (type == TYPE_FLOAT) {
        float v = std::numeric_limits<float>::lowest();
        memcpy(dest, &v, sizeof(float));
    } else {
        memset(dest, 0, len);
    }
}

inline void write_max_raw(char *dest, ColType type, int len) {
    if (type == TYPE_INT) {
        int v = std::numeric_limits<int>::max();
        memcpy(dest, &v, sizeof(int));
    } else if (type == TYPE_FLOAT) {
        float v = std::numeric_limits<float>::max();
        memcpy(dest, &v, sizeof(float));
    } else {
        memset(dest, static_cast<unsigned char>(0xff), len);
    }
}
