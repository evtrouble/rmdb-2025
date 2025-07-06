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

#include <assert.h>

#include <memory>

#include "bitmap.h"
#include "common/context.h"
#include "rm_defs.h"
#include "rm_manager.h"

class RmManager;

/* 对表数据文件中的页面进行封装 */
struct RmPageHandle
{
    const RmFileHdr *file_hdr; // 当前页面所在文件的文件头指针
    Page *page;                // 页面的实际数据，包括页面存储的数据、元信息等
    RmPageHdr *page_hdr;       // page->data的第一部分，存储页面元信息，指针指向首地址，长度为sizeof(RmPageHdr)
    char *bitmap;              // page->data的第二部分，存储页面的bitmap，指针指向首地址，长度为file_hdr->bitmap_size
    char *slots;               // page->data的第三部分，存储表的记录，指针指向首地址，每个slot的长度为file_hdr->record_size

    RmPageHandle(const RmFileHdr *fhdr_, Page *page_) : file_hdr(fhdr_), page(page_)
    {
        page_hdr = reinterpret_cast<RmPageHdr *>(page->get_data() + page->OFFSET_PAGE_HDR);
        bitmap = page->get_data() + sizeof(RmPageHdr) + page->OFFSET_PAGE_HDR;
        slots = bitmap + file_hdr->bitmap_size;
    }

    // 返回指定slot_no的slot存储首地址
    char *get_slot(int slot_no) const
    {
        return slots + slot_no * file_hdr->record_size; // slots的首地址 + slot个数 * 每个slot的大小(每个record的大小)
    }
};

/* 每个RmFileHandle对应一个表的数据文件，里面有多个page，每个page的数据封装在RmPageHandle中 */
class RmFileHandle
{
    friend class RmScan;
    friend class RmManager;
    friend class RecoveryManager;

private:
    RmManager *rm_manager_; // 记录管理器，用于管理表的数据文件
    struct FileHdr
    {
        int fd_;                 // 打开文件后产生的文件句柄
        RmFileHdr file_hdr_;     // 文件头，维护当前表文件的元数据
        std::shared_mutex lock_; // 锁，用于保护文件头的读写操作
        FileHdr(int fd) : fd_(fd) {}
    } heap, history;

    bool is_deleted_ = false; // 标记文件是否被删除

    struct CleaningProgress
    {
        int current_page{RM_FIRST_RECORD_PAGE};           // 当前清理到的页面编号
        size_t pages_scanned{0};                          // 本轮已扫描的页面数
        static constexpr size_t MAX_PAGES_PER_SCAN = 100; // 每轮最大扫描页数
    };
    CleaningProgress cleaning_progress_; // 清理进度记录

public:
    RmFileHandle(RmManager *rm_manager, int fd, int fd_sub)
        : rm_manager_(rm_manager), heap(fd), history(fd_sub)
    {
        DiskManager *disk_manager_ = rm_manager_->disk_manager_;
        // 注意：这里从磁盘中读出文件描述符为fd的文件的file_hdr，读到内存中
        // 这里实际就是初始化file_hdr，只不过是从磁盘中读出进行初始化
        // init file_hdr_
        disk_manager_->read_page(fd, RM_FILE_HDR_PAGE, (char *)&heap.file_hdr_, sizeof(heap.file_hdr_));
        // disk_manager管理的fd对应的文件中，设置从file_hdr_.num_pages开始分配page_no
        disk_manager_->set_fd2pageno(fd, heap.file_hdr_.num_pages);

        disk_manager_->read_page(fd_sub, RM_FILE_HDR_PAGE, (char *)&history.file_hdr_, sizeof(history.file_hdr_));
        // disk_manager管理的fd对应的文件中，设置从file_hdr_.num_pages开始分配page_no
        history.file_hdr_.num_pages = 1;
        history.file_hdr_.first_free_page_no = RM_NO_PAGE;
        disk_manager_->set_fd2pageno(fd_sub, history.file_hdr_.num_pages);
    }

    ~RmFileHandle()
    {
        DiskManager *disk_manager_ = rm_manager_->disk_manager_;
        if (is_deleted_)
        {
            std::string file_name = disk_manager_->get_file_name(heap.fd_);
            std::string file_name_history = disk_manager_->get_file_name(history.fd_);
            // 如果文件被标记为已删除，则不需要写回file_hdr到磁盘
            rm_manager_->close_file(this, false);
            disk_manager_->destroy_file(file_name);
            disk_manager_->destroy_file(file_name_history);
        }
        else
            rm_manager_->close_file(this);
    }

    int get_approximate_num() { return heap.file_hdr_.num_pages * get_num_records_per_page(); }

    RmFileHdr get_file_hdr() const { return heap.file_hdr_; }
    int get_num_records_per_page() const { return heap.file_hdr_.num_records_per_page; }
    int get_record_size() const { return heap.file_hdr_.record_size; }
    int GetFd() { return heap.fd_; }
    inline void mark_deleted() { is_deleted_ = true; } // 标记文件为已删除
    inline int get_page_num()
    {
        std::shared_lock lock(heap.lock_);
        return heap.file_hdr_.num_pages;
    }
    inline BufferPoolManager *get_buffer_pool_manager() const
    {
        return rm_manager_->buffer_pool_manager_;
    }

    /* 判断指定位置上是否已经存在一条记录，通过Bitmap来判断 */
    inline bool is_record(const RmPageHandle &page_handle, const Rid &rid)
    {
        return Bitmap::is_set(page_handle.bitmap, rid.slot_no); // page的slot_no位置上是否有record
    }

    std::unique_ptr<RmRecord> get_record(const Rid &rid, Context *context);
    std::vector<std::pair<std::unique_ptr<RmRecord>, int>> get_records(int page_no, Context *context);

    Rid insert_record(char *buf, Context *context);

    void insert_record(const Rid &rid, char *buf);
    void recovery_insert_record(const Rid &rid, char *buf);

    void delete_record(const Rid &rid, Context *context);
    void recovery_delete_record(const Rid &rid);

    void update_record(const Rid &rid, char *buf, Context *context);
    // void recovery_update_record(const Rid &rid);

    void abort_insert_record(const Rid &rid);
    void abort_delete_record(const Rid &rid, char *buf);
    void abort_update_record(const Rid &rid, char *buf);

    RmPageHandle create_new_page_handle(FileHdr &hdr);

    RmPageHandle fetch_page_handle(FileHdr &hdr, int page_no);
    void ensure_file_size();

    void clean_page(int page_no, TransactionManager *txn_mgr, timestamp_t watermark);

    /**
     * @brief 清理表中一批页面的过期版本
     * @param txn_mgr 事务管理器
     * @param watermark 水位线时间戳
     * @return 是否完成了当前表的一轮完整扫描
     */
    bool clean_pages(TransactionManager *txn_mgr, timestamp_t watermark);

    std::unique_ptr<RmRecord> GetVisibleRecord(const Rid &rid, Transaction *current_txn);
    std::unique_ptr<RmRecord> GetHistoryVisibleRecord(Rid &history_rid, Transaction *current_txn);
    Rid UpdateUndoLink(char *buf, Context *context);

private:
    RmPageHandle create_page_handle(FileHdr &hdr);
    Rid insert_record(char *buf, Context *context, FileHdr &hdr);
    void TruncateVersionChain(Rid rid, timestamp_t watermark, TransactionManager *txn_manager);
    void DeleteVersionChain(Rid rid, timestamp_t watermark, TransactionManager *txn_manager);
    void DeleteVersionChainInPage(Rid start_rid, RmPageHandle &page_handle,
                                  timestamp_t watermark, TransactionManager *txn_manager);
    void release_page_handle(FileHdr &hdr, RmPageHandle &page_handle);
};