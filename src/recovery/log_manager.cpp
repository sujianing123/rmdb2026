/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include <cstring>
#include <memory>
#include <unistd.h>
#include "log_manager.h"

/**
 * @description: 添加日志记录到日志缓冲区中，并返回日志记录号
 * @param {LogRecord*} log_record 要写入缓冲区的日志记录
 * @return {lsn_t} 返回该日志的日志记录号
 */
lsn_t LogManager::add_log_to_buffer(LogRecord* log_record) {
    if (log_record == nullptr) {
        return INVALID_LSN;
    }
    std::scoped_lock<std::mutex> lock(latch_);
    if (log_record->log_tot_len_ <= 0 || log_record->log_tot_len_ > LOG_BUFFER_SIZE) {
        throw RMDBError("Invalid log record size");
    }
    if (log_buffer_.is_full(static_cast<int>(log_record->log_tot_len_))) {
        if (log_buffer_.offset_ > 0) {
            disk_manager_->write_log(log_buffer_.buffer_, log_buffer_.offset_);
            if (disk_manager_->GetLogFd() != -1) {
                fsync(disk_manager_->GetLogFd());
            }
            memset(log_buffer_.buffer_, 0, sizeof(log_buffer_.buffer_));
            log_buffer_.offset_ = 0;
        }
    }
    log_record->lsn_ = global_lsn_.fetch_add(1);
    log_record->serialize(log_buffer_.buffer_ + log_buffer_.offset_);
    log_buffer_.offset_ += static_cast<int>(log_record->log_tot_len_);
    return log_record->lsn_;
}

/**
 * @description: 把日志缓冲区的内容刷到磁盘中，由于目前只设置了一个缓冲区，因此需要阻塞其他日志操作
 */
void LogManager::flush_log_to_disk() {
    std::scoped_lock<std::mutex> lock(latch_);
    if (log_buffer_.offset_ <= 0) {
        return;
    }
    disk_manager_->write_log(log_buffer_.buffer_, log_buffer_.offset_);
    if (disk_manager_->GetLogFd() != -1) {
        fsync(disk_manager_->GetLogFd());
    }
    lsn_t max_lsn = INVALID_LSN;
    int offset = 0;
    while (offset + LOG_HEADER_SIZE <= log_buffer_.offset_) {
        lsn_t cur_lsn = *reinterpret_cast<const lsn_t *>(log_buffer_.buffer_ + offset + OFFSET_LSN);
        uint32_t len = *reinterpret_cast<const uint32_t *>(log_buffer_.buffer_ + offset + OFFSET_LOG_TOT_LEN);
        if (len == 0) {
            break;
        }
        if (cur_lsn > max_lsn) {
            max_lsn = cur_lsn;
        }
        offset += static_cast<int>(len);
    }
    persist_lsn_ = max_lsn;
    memset(log_buffer_.buffer_, 0, sizeof(log_buffer_.buffer_));
    log_buffer_.offset_ = 0;
}

void LogManager::flush_log_to_lsn(lsn_t target_lsn) {
    if (target_lsn == INVALID_LSN) {
        return;
    }
    if (persist_lsn_ >= target_lsn) {
        return;
    }
    flush_log_to_disk();
}
