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
#include <unordered_set>
#include "log_manager.h"
#include "transaction/transaction_manager.h"
// 移除全局锁，使用缓冲区锁
lsn_t LogManager::add_log_to_buffer(LogRecord* log_record) {
    // 直接调用无锁版本（现在实际有缓冲区锁）
    return add_log_to_buffer_without_lock(log_record);
}

lsn_t LogManager::add_log_to_buffer_without_lock(LogRecord* log_record) {
    int current_index = active_buffer_index_.load(std::memory_order_acquire);
    LogBuffer* active_buffer = &log_buffers_[current_index];
    
    // 在缓冲区锁保护下检查空间
    std::lock_guard buffer_lock(active_buffer->latch_);
    if (active_buffer->is_full(log_record->log_tot_len_)) {
        // 空间不足需要交换缓冲区
        swap_buffers();
        current_index = active_buffer_index_.load(std::memory_order_acquire);
        active_buffer = &log_buffers_[current_index];
        
        // 获取新缓冲区的锁
        active_buffer->latch_.lock();
    }
    
    // 分配日志号并追加日志
    log_record->lsn_ = global_lsn_.fetch_add(1, std::memory_order_relaxed);
    active_buffer->append(log_record);
    
    // 如果缓冲区接近满，通知后台线程
    if (active_buffer->offset_ > LOG_BUFFER_SIZE * 0.8) {
        flush_cv_.notify_one();
    }
    
    return log_record->lsn_;
}

void LogManager::swap_buffers() {
    int new_index = 1 - active_buffer_index_.load(std::memory_order_acquire);
    
    // 原子交换缓冲区
    int old_index = active_buffer_index_.exchange(new_index, std::memory_order_acq_rel);
    
    // 获取原缓冲区的锁并刷盘
    LogBuffer* old_buffer = &log_buffers_[old_index];
    {
        std::lock_guard lock(old_buffer->latch_);
        if (old_buffer->size() > 0) {
            disk_manager_->write_log(old_buffer->buffer_, old_buffer->size());
            persist_lsn_.store(global_lsn_.load() - 1, std::memory_order_release);
            old_buffer->reset();
        }
    }
    
    // 通知后台线程
    flush_cv_.notify_one();
}

void LogManager::flush_log_to_disk() {
    // 刷非活跃缓冲区
    int inactive_index = 1 - active_buffer_index_.load(std::memory_order_acquire);
    LogBuffer* inactive_buffer = &log_buffers_[inactive_index];
    {
        std::lock_guard lock(inactive_buffer->latch_);
        if (inactive_buffer->size() > 0) {
            disk_manager_->write_log(inactive_buffer->buffer_, inactive_buffer->size());
            persist_lsn_.store(global_lsn_.load() - 1, std::memory_order_release);
            inactive_buffer->reset();
        }
    }
    
    // 刷活跃缓冲区（需要临时交换）
    int current = active_buffer_index_.load(std::memory_order_acquire);
    LogBuffer* active_buffer = &log_buffers_[current];
    {
        std::lock_guard lock(active_buffer->latch_);
        if (active_buffer->size() > 0) {
            disk_manager_->write_log(active_buffer->buffer_, active_buffer->size());
            persist_lsn_.store(global_lsn_.load() - 1, std::memory_order_release);
            active_buffer->reset();
        }
    }
}

void LogManager::flush_log_to_disk_periodically() {
    while (!shutdown_) {
        // 获取非活跃缓冲区索引
        int inactive_index = 1 - active_buffer_index_.load(std::memory_order_acquire);
        LogBuffer* inactive_buffer = &log_buffers_[inactive_index];
        
        {
            std::unique_lock lock(flush_mutex_);
            // 等待通知或超时
            flush_cv_.wait_for(lock, std::chrono::milliseconds(10), [this] {
                return shutdown_.load();
            });
            
            if (shutdown_) break;
        }
        
        // 检查非活跃缓冲区
        if (inactive_buffer->size() > 0) {
            std::lock_guard buffer_lock(inactive_buffer->latch_);
            if (inactive_buffer->size() > 0) {
                disk_manager_->write_log(inactive_buffer->buffer_, inactive_buffer->size());
                persist_lsn_.store(global_lsn_.load() - 1, std::memory_order_release);
                inactive_buffer->reset();
            }
        }
    }
    
    // 退出前确保所有日志刷盘
    flush_log_to_disk();
}

void LogManager::create_static_check_point(TransactionManager *txn_mgr)
{
    std::lock_guard lock(latch_);
    flush_log_to_disk();

    int offset = 0;
    buffer_pool_manager_->force_flush_all_pages();

    std::unordered_set<int> finish_txns_;
    LogRecord *log_record = nullptr;
    while (true)
    {
        log_record = read_log(offset);
        if (log_record == nullptr)
        {
            break;
        }
        offset += log_record->log_tot_len_;
        if (log_record->log_type_ == LogType::COMMIT || log_record->log_type_ == LogType::ABORT)
        {
            finish_txns_.insert(log_record->log_tid_);
        }
        delete log_record;
    }

    offset = 0;
    disk_manager_->create_new_log_file();
    while (true)
    {
        log_record = read_log(offset);
        if (log_record == nullptr)
        {
            break;
        }
        offset += log_record->log_tot_len_;
        if (finish_txns_.find(log_record->log_tid_) == finish_txns_.end())
        {
            add_log_to_buffer_without_lock(log_record);
        }
        delete log_record;
    }
    disk_manager_->change_log_file();
    flush_log_to_disk();
    txn_mgr->flush_txn_id();
}

LogRecord *LogManager::read_log(long long offset)
{
    // 读取日志记录头
    char log_header[LOG_HEADER_SIZE];
    if (disk_manager_->read_log(log_header, LOG_HEADER_SIZE, offset) == 0)
    {
        return nullptr;
    }
    // 解析日志记录头
    LogType log_type = *reinterpret_cast<const LogType *>(log_header);
    uint32_t log_size = *reinterpret_cast<const uint32_t *>(log_header + OFFSET_LOG_TOT_LEN);
    // 读取日志记录
    char log_data[log_size];
    disk_manager_->read_log(log_data, log_size, offset);
    // 解析日志记录
    LogRecord *log_record = nullptr;
    switch (log_type)
    {
    case BEGIN:
        log_record = new BeginLogRecord();
        break;
    case COMMIT:
        log_record = new CommitLogRecord();
        break;
    case ABORT:
        log_record = new AbortLogRecord();
        break;
    case UPDATE:
        log_record = new UpdateLogRecord();
        break;
    case INSERT:
        log_record = new InsertLogRecord();
        break;
    case DELETE:
        log_record = new DeleteLogRecord();
        break;
    }

    if (log_record != nullptr)
    {
        log_record->deserialize(log_data);
    }
    return log_record;
}