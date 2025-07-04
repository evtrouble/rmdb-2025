#include "rm_manager.h"
#include "rm_file_handle.h"

std::shared_ptr<RmFileHandle> RmManager::open_file(const std::string &filename)
{
    int fd = disk_manager_->open_file(filename);
    int fd_sub = disk_manager_->open_file(filename + ".sub");
    return std::make_shared<RmFileHandle>(this, fd, fd_sub);
}

/**
 * @description: 关闭表的数据文件
 * @param {RmFileHandle*} file_handle 要关闭文件的句柄
 */
void RmManager::close_file(const RmFileHandle *file_handle, bool flush)
{
    auto &heap = file_handle->heap;
    auto &history = file_handle->history;
    if (flush)
    {
        disk_manager_->write_page(heap.fd_, RM_FILE_HDR_PAGE, 
            (char *)&heap.file_hdr_, sizeof(heap.file_hdr_));
        disk_manager_->write_page(history.fd_, RM_FILE_HDR_PAGE, 
            (char *)&history.file_hdr_, sizeof(history.file_hdr_));
    }
    // 缓冲区的所有页刷到磁盘，注意这句话必须写在close_file前面
    buffer_pool_manager_->remove_all_pages(heap.fd_, flush);
    disk_manager_->close_file(heap.fd_);
    buffer_pool_manager_->remove_all_pages(history.fd_, flush);
    disk_manager_->close_file(history.fd_);
}