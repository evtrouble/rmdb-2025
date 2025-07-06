/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "rm_file_handle.h"
#include "transaction/transaction_manager.h"

Rid RmFileHandle::UpdateUndoLink(char *buf, Context *context)
{
    return insert_record(buf, context, history);
}

void RmFileHandle::TruncateVersionChain(Rid rid, timestamp_t watermark, TransactionManager *txn_manager)
{
    std::optional<RmPageHandle> current_page_handle;
    std::unique_ptr<std::shared_lock<std::shared_mutex>> current_read_lock;
    std::unique_ptr<std::lock_guard<std::shared_mutex>> current_write_lock;
    int current_page_no = -1;
    bool has_write_lock = false; // 跟踪当前是否持有写锁

    while (rid.is_vaild())
    {
        if (current_page_no != rid.page_no)
        {
            // 切换到新页面，初始获取读锁
            RmPageHandle next_page_handle = fetch_page_handle(history, rid.page_no);
            auto next_read_lock = std::make_unique<std::shared_lock<std::shared_mutex>>(next_page_handle.page->latch_);

            // 释放前一个页面的锁
            if (current_page_handle.has_value())
            {
                if (has_write_lock)
                {
                    current_write_lock.reset();
                }
                else
                {
                    current_read_lock.reset();
                }
                rm_manager_->buffer_pool_manager_->unpin_page(current_page_handle->page->get_page_id(), has_write_lock);
            }

            current_page_handle = std::move(next_page_handle);
            current_read_lock = std::move(next_read_lock);
            current_write_lock.reset();
            current_page_no = rid.page_no;
            has_write_lock = false;
        }

        char *data = current_page_handle->get_slot(rid.slot_no);
        txn_id_t txn_id = txn_manager->get_record_txn_id(data);
        Transaction *record_txn = txn_manager->get_or_create_transaction(txn_id);
        Rid next_rid = txn_manager->get_rid(data);

        if (txn_manager->need_clean(record_txn, watermark))
        {
            // 需要清理，断开版本链
            txn_manager->set_rid(data, Rid{.page_no = -1});

            // 检查下一个版本是否在同一页面
            if (next_rid.is_vaild() && next_rid.page_no == current_page_no)
            {
                // 同页面：需要锁升级（读锁 -> 写锁）
                if (!has_write_lock)
                {
                    // 执行锁升级
                    current_read_lock.reset(); // 释放读锁
                    current_write_lock = std::make_unique<std::lock_guard<std::shared_mutex>>(current_page_handle->page->latch_);
                    has_write_lock = true;
                }
                // 在当前页面继续删除操作
                DeleteVersionChainInPage(next_rid, current_page_handle.value(), watermark, txn_manager);
            }
            else
            {
                // 跨页面：释放当前页面，调用标准删除函数
                if (has_write_lock)
                {
                    current_write_lock.reset();
                }
                else
                {
                    current_read_lock.reset();
                }
                rm_manager_->buffer_pool_manager_->unpin_page(current_page_handle->page->get_page_id(), has_write_lock);
                current_page_handle.reset();
                current_page_no = -1;
                has_write_lock = false;

                DeleteVersionChain(next_rid, watermark, txn_manager);
            }
            break;
        }

        rid = next_rid;
    }

    // 清理资源
    if (current_page_handle.has_value())
    {
        if (has_write_lock)
        {
            current_write_lock.reset();
        }
        else
        {
            current_read_lock.reset();
        }
        rm_manager_->buffer_pool_manager_->unpin_page(current_page_handle->page->get_page_id(), has_write_lock);
    }
}
void RmFileHandle::DeleteVersionChain(Rid rid, timestamp_t watermark, TransactionManager *txn_manager)
{
    std::optional<RmPageHandle> current_page_handle;
    std::unique_ptr<std::lock_guard<std::shared_mutex>> current_lock;
    int current_page_no = -1;

    while (rid.is_vaild())
    {
        if (current_page_no != rid.page_no)
        {
            RmPageHandle next_page_handle = fetch_page_handle(history, rid.page_no);
            auto next_lock = std::make_unique<std::lock_guard<std::shared_mutex>>(next_page_handle.page->latch_);

            if (current_page_handle.has_value())
            {
                current_lock.reset();
                rm_manager_->buffer_pool_manager_->unpin_page(current_page_handle->page->get_page_id(), true);
            }

            current_page_handle = std::move(next_page_handle);
            current_lock = std::move(next_lock);
            current_page_no = rid.page_no;
        }

        char *data = current_page_handle->get_slot(rid.slot_no);
        txn_id_t txn_id = txn_manager->get_record_txn_id(data);
        Transaction *record_txn = txn_manager->get_or_create_transaction(txn_id);

        Rid next_rid = txn_manager->get_rid(data);

        // 删除当前记录
        Bitmap::reset(current_page_handle->bitmap, rid.slot_no);
        --current_page_handle->page_hdr->num_records;

        if (current_page_handle->page_hdr->num_records == get_num_records_per_page() - 1)
        {
            release_page_handle(history, *current_page_handle);
        }

        record_txn->release();
        rid = next_rid;
    }

    if (current_page_handle.has_value())
    {
        current_lock.reset();
        rm_manager_->buffer_pool_manager_->unpin_page(current_page_handle->page->get_page_id(), true);
    }
}
std::unique_ptr<RmRecord> RmFileHandle::GetVisibleRecord(const Rid &rid, Transaction *current_txn)
{
    TransactionManager *txn_manager = current_txn->get_txn_manager();

    RmPageHandle page_handle = fetch_page_handle(heap, rid.page_no);
    std::shared_lock lock(page_handle.page->latch_);
    if (!is_record(page_handle, rid))
    {
        rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
        throw RecordNotFoundError(rid.page_no, rid.slot_no);
    }

    char *data = page_handle.get_slot(rid.slot_no);
    txn_id_t txn_id = txn_manager->get_record_txn_id(data);
    Transaction *record_txn = txn_manager->get_or_create_transaction(txn_id);

    // 1. 检查是否需要查找版本链
    if (!txn_manager->need_find_version_chain(record_txn, current_txn))
    {
        // 需要查找版本链，让上层处理
        if (txn_manager->is_deleted(txn_id))
        {
            rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
            return nullptr;
        }
        auto record = std::make_unique<RmRecord>(get_record_size());
        memcpy(record->data, data, get_record_size());
        rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
        return record;
    }

    Rid history_rid = txn_manager->get_rid(data);
    rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
    return GetHistoryVisibleRecord(history_rid, current_txn);
}
std::unique_ptr<RmRecord> RmFileHandle::GetHistoryVisibleRecord(Rid &history_rid, Transaction *current_txn)
{
    TransactionManager *txn_manager = current_txn->get_txn_manager();

    std::optional<RmPageHandle> current_page_handle;
    std::unique_ptr<std::shared_lock<std::shared_mutex>> current_lock;
    int current_page_no = -1;

    while (history_rid.is_vaild())
    {
        if (current_page_no != history_rid.page_no)
        {
            RmPageHandle next_page_handle = fetch_page_handle(history, history_rid.page_no);
            auto next_lock = std::make_unique<std::shared_lock<std::shared_mutex>>(next_page_handle.page->latch_);

            if (current_page_handle.has_value())
            {
                current_lock.reset();
                rm_manager_->buffer_pool_manager_->unpin_page(current_page_handle->page->get_page_id(), false);
            }

            current_page_handle = std::move(next_page_handle);
            current_lock = std::move(next_lock);
            current_page_no = history_rid.page_no;
        }

        char *data = current_page_handle->get_slot(history_rid.slot_no);
        txn_id_t txn_id = txn_manager->get_record_txn_id(data);
        Transaction *record_txn = txn_manager->get_or_create_transaction(txn_id);

        if (!txn_manager->need_find_version_chain(record_txn, current_txn))
        {
            if (txn_manager->is_deleted(txn_id))
            {
                current_lock.reset();
                rm_manager_->buffer_pool_manager_->unpin_page(current_page_handle->page->get_page_id(), false);
                return nullptr;
            }

            auto record = std::make_unique<RmRecord>(get_record_size());
            memcpy(record->data, data, get_record_size());

            current_lock.reset();
            rm_manager_->buffer_pool_manager_->unpin_page(current_page_handle->page->get_page_id(), false);
            return record;
        }

        history_rid = txn_manager->get_rid(data);
    }

    if (current_page_handle.has_value())
    {
        current_lock.reset();
        rm_manager_->buffer_pool_manager_->unpin_page(current_page_handle->page->get_page_id(), false);
    }

    return nullptr;
}
/**
 * @description: 获取当前表中记录号为rid的记录
 * @param {Rid&} rid 记录号，指定记录的位置
 * @param {Context*} context
 * @return {unique_ptr<RmRecord>} rid对应的记录对象指针
 */
std::unique_ptr<RmRecord> RmFileHandle::get_record(const Rid &rid, Context *context)
{
    // 1. 获取指定记录所在的page handle
    return GetVisibleRecord(rid, context->txn_);
}

std::vector<std::pair<std::unique_ptr<RmRecord>, int>> RmFileHandle::get_records(int page_no, Context *context)
{
    // 1. 获取指定记录所在的page handle
    RmPageHandle page_handle = fetch_page_handle(heap, page_no);
    std::shared_lock lock(page_handle.page->latch_);
    std::vector<std::pair<std::unique_ptr<RmRecord>, int>> records;
    int slot_no = -1;
    records.reserve(get_num_records_per_page()); // 预分配空间，避免多次扩容
    TransactionManager *txn_manager = context->txn_->get_txn_manager();

    while (true)
    {
        slot_no = Bitmap::next_bit(true, page_handle.bitmap, get_num_records_per_page(), slot_no);

        if (slot_no >= get_num_records_per_page())
        {
            // 如果没有找到空闲位置，则退出循环
            break;
        }

        char *data = page_handle.get_slot(slot_no);
        txn_id_t txn_id = txn_manager->get_record_txn_id(data);
        Transaction *record_txn = txn_manager->get_or_create_transaction(txn_id);

        // 1. 检查是否需要查找版本链
        if (txn_manager->need_find_version_chain(record_txn, context->txn_))
        {
            // 需要查找版本链，让上层处理
            Rid rid = txn_manager->get_rid(data);
            records.emplace_back(std::make_pair(GetHistoryVisibleRecord(rid, context->txn_), slot_no));
            continue;
        }

        // 2. 当前版本可见，检查是否是删除记录
        bool is_deleted = txn_manager->is_deleted(txn_id);
        if (is_deleted)
        {
            // 记录已被删除，跳过
            continue;
        }

        // 3. 记录可见且未删除，复制数据
        auto record = std::make_unique<RmRecord>(heap.file_hdr_.record_size);
        memcpy(record->data, data, heap.file_hdr_.record_size);
        records.emplace_back(std::make_pair(std::move(record), slot_no));
    }

    lock.unlock();
    rm_manager_->buffer_pool_manager_->unpin_page({heap.fd_, page_no}, false);

    records.erase(std::remove_if(records.begin(), records.end(), [&](const auto &a)
                                 { return a.first == nullptr; }),
                  records.end());
    return records;
}

Rid RmFileHandle::insert_record(char *buf, Context *context)
{
    TransactionManager *txn_mgr = context->txn_->get_txn_manager();
    if (txn_mgr->get_concurrency_mode() == ConcurrencyMode::MVCC)
    {
        txn_mgr->set_record_txn_id(buf, context->txn_, false);
        txn_mgr->set_rid(buf, Rid{.page_no = -1});
    }

    return insert_record(buf, context, heap);
}

/**
 * @description: 在当前表中插入一条记录，不指定插入位置
 * @param {char*} buf 要插入的记录的数据
 * @param {Context*} context
 * @return {Rid} 插入的记录的记录号（位置）
 */

Rid RmFileHandle::insert_record(char *buf, Context *context, FileHdr &hdr)
{
    while (true)
    { // 循环尝试，直到插入成功
        // 1. 获取一个可能有空闲空间的页面
        RmPageHandle page_handle = create_page_handle(hdr);

        // 2. 获取页面锁
        std::lock_guard lock(page_handle.page->latch_);

        // 3. 在page handle中尝试找到空闲slot位置
        int slot_no = Bitmap::first_bit(false, page_handle.bitmap, get_num_records_per_page());

        // 如果这个页面已经没有空闲slot，释放这个页面并继续尝试
        if (slot_no >= get_num_records_per_page())
        {
            rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
            continue;
        }

        // 4. 找到空闲位置，设置bitmap
        Bitmap::set(page_handle.bitmap, slot_no); // 立即标记为已使用，防止其他进程选中同一个slot

        // 5. 复制数据到slot
        char *slot = page_handle.get_slot(slot_no);
        memcpy(slot, buf, get_record_size());

        // 6. 更新记录数
        ++page_handle.page_hdr->num_records;

        // 7. 如果页面已满，更新空闲页面链表
        if (page_handle.page_hdr->num_records == get_num_records_per_page())
        {
            std::lock_guard file_lock(hdr.lock_);
            if (hdr.file_hdr_.first_free_page_no == page_handle.page->get_page_id().page_no)
            {
                hdr.file_hdr_.first_free_page_no = page_handle.page_hdr->next_free_page_no;
            }
        }

        // 8. 创建返回的RID
        Rid rid{page_handle.page->get_page_id().page_no, slot_no};

        // 9. 解除页面固定
        rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), true);

        return rid;
    }
}

/**
 * @description: 在当前表中的指定位置插入一条记录
 * @param {Rid&} rid 要插入记录的位置
 * @param {char*} buf 要插入记录的数据
 */
void RmFileHandle::insert_record(const Rid &rid, char *buf)
{
    // 1. 获取页面句柄
    RmPageHandle page_handle = fetch_page_handle(heap, rid.page_no);
    std::lock_guard lock(page_handle.page->latch_);

    // 2. 检查该位置是否已经有记录
    bool is_occupied = is_record(page_handle, rid);
    if (is_occupied)
    {
        rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
        throw RMDBError("Cannot insert record: slot is already occupied");
    }

    // 3. 复制数据到指定slot
    memcpy(page_handle.get_slot(rid.slot_no), buf, get_record_size());

    // 4. 更新bitmap和记录数
    Bitmap::set(page_handle.bitmap, rid.slot_no);
    ++page_handle.page_hdr->num_records;

    // {
    //     std::lock_guard lock(lock_);
    //     if (page_handle.page_hdr->num_records == file_hdr_.num_records_per_page)
    //         file_hdr_.first_free_page_no = page_handle.page_hdr->next_free_page_no;
    // }
    rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), true);
}

void RmFileHandle::recovery_insert_record(const Rid &rid, char *buf)
{
    // 1. 获取页面句柄
    RmPageHandle page_handle = fetch_page_handle(heap, rid.page_no);
    std::lock_guard page_lock(page_handle.page->latch_);

    bool is_occupied = is_record(page_handle, rid);
    // 2. 复制数据到指定slot
    memcpy(page_handle.get_slot(rid.slot_no), buf, get_record_size());

    if (!is_occupied)
    {
        // 3. 更新bitmap和记录数
        Bitmap::set(page_handle.bitmap, rid.slot_no);
        ++page_handle.page_hdr->num_records;

        // if (page_handle.page_hdr->num_records == file_hdr_.num_records_per_page)
        // {
        //     std::lock_guard file_lock(lock_);
        //     if (file_hdr_.first_free_page_no == page_handle.page->get_page_id().page_no) {
        //         file_hdr_.first_free_page_no = page_handle.page_hdr->next_free_page_no;
        //     }
        // }
    }
    rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), true);
}

/**
 * @description: 删除记录文件中记录号为rid的记录
 * @param {Rid&} rid 要删除的记录的记录号（位置）
 * @param {Context*} context
 */
void RmFileHandle::delete_record(const Rid &rid, Context *context)
{
    // 1. 获取指定记录所在的page handle
    RmPageHandle page_handle = fetch_page_handle(heap, rid.page_no);
    std::lock_guard lock(page_handle.page->latch_);

    // 2. 检查记录是否存在
    if (!is_record(page_handle, rid))
    {
        rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
        throw RecordNotFoundError(rid.page_no, rid.slot_no);
    }

    // 3. 更新bitmap，标记slot为空闲
    // Bitmap::reset(page_handle.bitmap, rid.slot_no);
    // page_handle.page_hdr->num_records--;

    TransactionManager *txn_mgr = context->txn_->get_txn_manager();
    char *data = page_handle.get_slot(rid.slot_no);
    if (txn_mgr->get_concurrency_mode() == ConcurrencyMode::MVCC)
    {
        txn_id_t txn_id = txn_mgr->get_record_txn_id(data);
        Transaction *record_txn = txn_mgr->get_or_create_transaction(txn_id);
        if (txn_mgr->is_write_conflict(record_txn, context->txn_))
        {
            rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
            throw TransactionAbortException(context->txn_->get_transaction_id(),
                                            AbortReason::UPGRADE_CONFLICT);
        }

        if (record_txn != context->txn_)
        {
            txn_mgr->set_rid(data, UpdateUndoLink(data, context));
            auto write_record = new WriteRecord(WType::DELETE_TUPLE, rm_manager_->disk_manager_->get_file_name(heap.fd_),
                                                rid, RmRecord(data, get_record_size()), record_txn);
            context->txn_->append_write_record(write_record);

            txn_mgr->set_record_txn_id(data, context->txn_, true);
        }
        else
        {
            txn_mgr->set_record_txn_id_without_dup(data, context->txn_, true);
        }
    }
    else
    {
        Bitmap::reset(page_handle.bitmap, rid.slot_no);
        --page_handle.page_hdr->num_records;
        // 4. 如果页面从满状态变为未满状态，需要更新空闲页面链表
        if (page_handle.page_hdr->num_records == get_num_records_per_page() - 1)
            release_page_handle(heap, page_handle);
    }

    rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), true);
}

void RmFileHandle::recovery_delete_record(const Rid &rid)
{
    // 1. 获取页面句柄
    RmPageHandle page_handle = fetch_page_handle(heap, rid.page_no);
    std::lock_guard lock(page_handle.page->latch_);

    bool is_occupied = is_record(page_handle, rid);
    if (is_occupied)
    {
        --page_handle.page_hdr->num_records;
        // 2. 更新bitmap和记录数
        Bitmap::reset(page_handle.bitmap, rid.slot_no);

        // 3. 如果页面从满状态变为未满状态，需要更新空闲页面链表
        if (page_handle.page_hdr->num_records == get_num_records_per_page() - 1)
            release_page_handle(heap, page_handle);
    }
    rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), is_occupied);
}

/**
 * @description: 更新记录文件中记录号为rid的记录
 * @param {Rid&} rid 要更新的记录的记录号（位置）
 * @param {char*} buf 新记录的数据
 * @param {Context*} context
 */
void RmFileHandle::update_record(const Rid &rid, char *buf, Context *context)
{
    // 1. 获取指定记录所在的page handle
    RmPageHandle page_handle = fetch_page_handle(heap, rid.page_no);
    std::lock_guard lock(page_handle.page->latch_);

    // 2. 检查记录是否存在
    if (!is_record(page_handle, rid))
    {
        rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
        throw RecordNotFoundError(rid.page_no, rid.slot_no);
    }

    TransactionManager *txn_mgr = context->txn_->get_txn_manager();
    char *data = page_handle.get_slot(rid.slot_no);
    if (txn_mgr->get_concurrency_mode() == ConcurrencyMode::MVCC)
    {
        txn_id_t txn_id = txn_mgr->get_record_txn_id(data);
        Transaction *record_txn = txn_mgr->get_or_create_transaction(txn_id);
        if (txn_mgr->is_write_conflict(record_txn, context->txn_))
        {
            rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
            throw TransactionAbortException(context->txn_->get_transaction_id(),
                                            AbortReason::UPGRADE_CONFLICT);
        }
        if (record_txn != context->txn_)
        {
            Rid history_rid = UpdateUndoLink(data, context);
            txn_mgr->set_rid(data, history_rid);
            auto write_record = new WriteRecord(WType::UPDATE_TUPLE, rm_manager_->disk_manager_->get_file_name(heap.fd_),
                                                rid, RmRecord(data, get_record_size()), record_txn);
            context->txn_->append_write_record(write_record);
            txn_mgr->set_rid(buf, history_rid);
            txn_mgr->set_record_txn_id(buf, context->txn_);
        }
        else
        {
            txn_mgr->set_record_txn_id_without_dup(buf, context->txn_);
            txn_mgr->set_rid(buf, txn_mgr->get_rid(data));
        }
    }

    memcpy(data, buf, get_record_size());
    rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), true);
}

/**
 * 以下函数为辅助函数，仅提供参考，可以选择完成如下函数，也可以删除如下函数，在单元测试中不涉及如下函数接口的直接调用
 */
/**
 * @description: 获取指定页面的页面句柄
 * @param {int} page_no 页面号
 * @return {RmPageHandle} 指定页面的句柄
 */
RmPageHandle RmFileHandle::fetch_page_handle(FileHdr &hdr, int page_no)
{
    // 检查page_no的有效性
    {
        std::shared_lock lock(hdr.lock_); // 添加共享锁保护file_hdr_访问
        if (page_no >= hdr.file_hdr_.num_pages)
        {
            throw PageNotExistError(std::string("Record File"), page_no);
        }
    }

    // 使用缓冲池获取指定页面
    Page *page = rm_manager_->buffer_pool_manager_->fetch_page(PageId{hdr.fd_, page_no});
    if (page == nullptr)
    {
        throw PageNotExistError(std::string("Record File"), page_no);
    }

    // 生成并返回page handle
    return RmPageHandle(&hdr.file_hdr_, page);
}

/**
 * @description: 创建一个新的page handle
 * @return {RmPageHandle} 新的PageHandle
 */
RmPageHandle RmFileHandle::create_new_page_handle(FileHdr &hdr)
{
    // 1.使用缓冲池来创建一个新page
    PageId new_page_id = {hdr.fd_, static_cast<int>(hdr.file_hdr_.num_pages)};
    Page *page = rm_manager_->buffer_pool_manager_->new_page(&new_page_id);
    if (page == nullptr)
    {
        throw std::runtime_error("Failed to create new page");
    }

    // 2.更新page handle中的相关信息
    RmPageHandle page_handle(&hdr.file_hdr_, page);

    // 初始化页头信息
    page_handle.page_hdr->next_free_page_no = hdr.file_hdr_.first_free_page_no;
    page_handle.page_hdr->num_records = 0; // 当前记录数为0

    // 初始化bitmap，将所有位都设置为0（表示所有slot都是空闲的）
    memset(page_handle.bitmap, 0, hdr.file_hdr_.bitmap_size);

    // 3.更新file_hdr_
    ++hdr.file_hdr_.num_pages;
    hdr.file_hdr_.first_free_page_no = new_page_id.page_no;
    return page_handle;
}

/**
 * @brief 创建或获取一个空闲的page handle
 *
 * @return RmPageHandle 返回生成的空闲page handle
 * @note pin the page, remember to unpin it outside!
 */
RmPageHandle RmFileHandle::create_page_handle(FileHdr &hdr)
{
    std::lock_guard lock(hdr.lock_);

    // 1. 判断file_hdr_中是否还有空闲页
    if (hdr.file_hdr_.first_free_page_no == RM_NO_PAGE)
    {
        // 1.1 没有空闲页：使用缓冲池来创建一个新page
        RmPageHandle new_handle = create_new_page_handle(hdr);
        // 将新页面设置为第一个空闲页
        // file_hdr_.first_free_page_no = file_hdr_.num_pages - 1;
        return new_handle;
    }
    // 1.2 有空闲页：直接获取第一个空闲页
    // 使用缓冲池获取指定页面
    Page *page = rm_manager_->buffer_pool_manager_->fetch_page(PageId{hdr.fd_, hdr.file_hdr_.first_free_page_no});
    if (page == nullptr)
    {
        throw PageNotExistError(std::string("Record File"), hdr.file_hdr_.first_free_page_no);
    }

    // 生成并返回page handle
    return RmPageHandle(&hdr.file_hdr_, page);
}

/**
 * @description: 当一个页面从没有空闲空间的状态变为有空闲空间状态时，更新文件头和页头中空闲页面相关的元数据
 */
void RmFileHandle::release_page_handle(FileHdr &hdr, RmPageHandle &page_handle)
{
    // 当page从已满变成未满，考虑如何更新：
    // 1. 将这个新的空闲页面插入到空闲页面链表的头部
    // 2. 让这个页面指向原来的第一个空闲页面
    std::lock_guard lock(hdr.lock_);
    page_handle.page_hdr->next_free_page_no = hdr.file_hdr_.first_free_page_no;
    hdr.file_hdr_.first_free_page_no = page_handle.page->get_page_id().page_no;
}

void RmFileHandle::abort_insert_record(const Rid &rid)
{
    // 1. 获取指定记录所在的page handle
    RmPageHandle page_handle = fetch_page_handle(heap, rid.page_no);
    std::lock_guard lock(page_handle.page->latch_);

    // 2. 检查记录是否存在
    // if (!is_record(page_handle, rid)) {
    //     rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
    //     throw RecordNotFoundError(rid.page_no, rid.slot_no);
    // }
    bool is_occupied = is_record(page_handle, rid);

    if (!is_occupied)
    {
        rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
        return; // 如果没有记录，直接返回
    }
    // 3. 更新bitmap，标记slot为空闲
    Bitmap::reset(page_handle.bitmap, rid.slot_no);
    --page_handle.page_hdr->num_records;

    // 4. 如果页面从满状态变为未满状态，需要更新空闲页面链表
    if (page_handle.page_hdr->num_records == get_num_records_per_page() - 1)
        release_page_handle(heap, page_handle);

    rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), true);
}

void RmFileHandle::abort_delete_record(const Rid &rid, char *buf)
{
    // 获取指定记录所在的page handle
    RmPageHandle page_handle = fetch_page_handle(heap, rid.page_no);
    std::lock_guard lock(page_handle.page->latch_);

    // 复制数据到指定slot
    memcpy(page_handle.get_slot(rid.slot_no), buf, get_record_size());

    // 更新bitmap和记录数
    if (!is_record(page_handle, rid))
    {
        ++page_handle.page_hdr->num_records;
        Bitmap::set(page_handle.bitmap, rid.slot_no);
        // std::lock_guard lock(lock_);
        // if (page_handle.page_hdr->num_records == file_hdr_.num_records_per_page)
        //     file_hdr_.first_free_page_no = page_handle.page_hdr->next_free_page_no;
    }

    rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), true);
}

void RmFileHandle::abort_update_record(const Rid &rid, char *buf)
{
    RmPageHandle page_handle = fetch_page_handle(heap, rid.page_no);
    std::lock_guard lock(page_handle.page->latch_);

    // 检查记录是否存在
    // if (!is_record(page_handle, rid)) {
    //     rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
    //     throw RecordNotFoundError(rid.page_no, rid.slot_no);
    // }

    if (!is_record(page_handle, rid))
    {
        ++page_handle.page_hdr->num_records;
        Bitmap::set(page_handle.bitmap, rid.slot_no);
        // std::lock_guard lock(lock_);
        // if (page_handle.page_hdr->num_records == file_hdr_.num_records_per_page)
        //     file_hdr_.first_free_page_no = page_handle.page_hdr->next_free_page_no;
    }
    memcpy(page_handle.get_slot(rid.slot_no), buf, get_record_size());
    rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), true);
}

void RmFileHandle::clean_page(int page_no, TransactionManager *txn_mgr, timestamp_t watermark)
{
    // 清理当前页面
    RmPageHandle page_handle = fetch_page_handle(heap, page_no);
    std::vector<std::pair<Transaction *, int>> to_delete;
    to_delete.reserve(get_num_records_per_page());

    // 扫描页面中的所有槽位
    Rid rid{.page_no = page_no};
    int slot_no = -1;

    {
        std::shared_lock read_lock(page_handle.page->latch_);
        if (page_handle.page_hdr->num_records == 0)
        {
            // 如果页面没有记录，直接解锁并返回
            rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), false);
            return;
        }

        while (true)
        {
            slot_no = Bitmap::next_bit(true, page_handle.bitmap, get_num_records_per_page(), slot_no);

            if (slot_no >= get_num_records_per_page())
            {
                break;
            }

            char *data = page_handle.get_slot(slot_no);
            txn_id_t txn_id = txn_mgr->get_record_txn_id(data);
            Transaction *record_txn = txn_mgr->get_or_create_transaction(txn_id);
            rid = txn_mgr->get_rid(data);
            if (txn_mgr->need_clean(record_txn, watermark))
            {
                txn_mgr->set_rid(data, Rid{.page_no = -1});
                DeleteVersionChain(rid, watermark, txn_mgr);
                if (txn_mgr->is_deleted(txn_id))
                    to_delete.emplace_back(std::make_pair(record_txn, slot_no));
            }
            else
            {
                TruncateVersionChain(rid, watermark, txn_mgr);
            }
        }
    }

    // 处理需要删除的记录
    if (to_delete.size())
    {
        std::lock_guard write_lock(page_handle.page->latch_);
        bool was_full = (page_handle.page_hdr->num_records == get_num_records_per_page());
        for (auto &[txn, slot_no] : to_delete)
        {
            Bitmap::reset(page_handle.bitmap, slot_no);
            txn->release();
        }
        page_handle.page_hdr->num_records -= to_delete.size();
        // 如果页面从满状态变为未满状态，需要更新空闲页面链表
        if (was_full)
        {
            release_page_handle(heap, page_handle);
        }
    }
    rm_manager_->buffer_pool_manager_->unpin_page(page_handle.page->get_page_id(), to_delete.size());
}

bool RmFileHandle::clean_pages(TransactionManager *txn_mgr, timestamp_t watermark)
{
    int num_pages = get_page_num();

    while (cleaning_progress_.current_page < num_pages &&
           cleaning_progress_.pages_scanned < CleaningProgress::MAX_PAGES_PER_SCAN)
    {

        clean_page(cleaning_progress_.current_page, txn_mgr, watermark);

        ++cleaning_progress_.current_page;
        ++cleaning_progress_.pages_scanned;
    }

    // 如果完成了所有页面的扫描,重置进度
    if (cleaning_progress_.current_page >= num_pages)
    {
        std::shared_lock file_lock(heap.lock_); // 再次检查表头,因为可能已经发生变化
        if (cleaning_progress_.current_page > heap.file_hdr_.num_pages)
        {
            cleaning_progress_.current_page = RM_FIRST_RECORD_PAGE;
            cleaning_progress_.pages_scanned = 0;
            return true; // 表示完成了一轮完整扫描
        }
    }

    // 如果达到了本轮最大页面扫描限制
    if (cleaning_progress_.pages_scanned >= CleaningProgress::MAX_PAGES_PER_SCAN)
    {
        cleaning_progress_.pages_scanned = 0;
        return false; // 表示本轮扫描未完成
    }

    return true;
}

void RmFileHandle::DeleteVersionChainInPage(Rid start_rid, RmPageHandle &page_handle,
                                            timestamp_t watermark, TransactionManager *txn_manager)
{
    Rid current_rid = start_rid;

    while (current_rid.is_vaild() && current_rid.page_no == page_handle.page->get_page_id().page_no)
    {
        char *data = page_handle.get_slot(current_rid.slot_no);
        txn_id_t txn_id = txn_manager->get_record_txn_id(data);
        Transaction *record_txn = txn_manager->get_or_create_transaction(txn_id);

        // 获取下一个版本RID
        Rid next_rid = txn_manager->get_rid(data);

        // 删除当前记录
        Bitmap::reset(page_handle.bitmap, current_rid.slot_no);
        --page_handle.page_hdr->num_records;

        record_txn->release();
        current_rid = next_rid;
    }

    // 检查是否需要释放页面
    if (page_handle.page_hdr->num_records == get_num_records_per_page() - 1)
    {
        release_page_handle(history, page_handle);
    }

    // 如果还有跨页面的版本需要删除
    if (current_rid.is_vaild())
    {
        DeleteVersionChain(current_rid, watermark, txn_manager);
    }
}