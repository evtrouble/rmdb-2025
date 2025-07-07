#include "lru_replacer.h"
#include <iostream>

LRUReplacer::LRUReplacer(size_t num_pages) : shards_(SHARD_COUNT), max_size_(num_pages) {}

bool LRUReplacer::victim_u(frame_id_t *frame_id)
{
    for (auto &shard : shards_)
    {
        std::lock_guard guard(shard.mtx);
        if (shard.lru_list.size())
        {
            *frame_id = shard.lru_list.back();
            shard.lru_list.pop_back();
            shard.lru_map.erase(*frame_id);
            return true;
        }
    }
    return false;
}

void LRUReplacer::pin_u(frame_id_t frame_id)
{
    auto &shard = get_shard(frame_id);
    std::lock_guard guard(shard.mtx);
    auto iter = shard.lru_map.find(frame_id);
    if (iter != shard.lru_map.end())
    {
        shard.lru_list.erase(iter->second);
        shard.lru_map.erase(iter);
    }
}

void LRUReplacer::unpin_u(frame_id_t frame_id)
{
    auto &shard = get_shard(frame_id);
    std::lock_guard guard(shard.mtx);
    auto iter = shard.lru_map.find(frame_id);
    if (iter != shard.lru_map.end())
    {
        // 如果已存在，先从列表中删除
        shard.lru_list.erase(iter->second);
        shard.lru_map.erase(iter);
    }
    // 添加到头部
    shard.lru_list.push_front(frame_id);
    shard.lru_map[frame_id] = shard.lru_list.begin();
}

size_t LRUReplacer::Size_u()
{
    size_t size = 0;
    for (auto &shard : shards_)
    {
        std::lock_guard guard(shard.mtx);
        size += shard.lru_list.size();
    }
    return size;
}
bool LRUReplacer::victim(frame_id_t *frame_id)
{
    // 使用RAII方式加锁，保证线程安全
    std::scoped_lock lock{latch_};

    // 如果没有可替换的页面，返回false
    if (LRUlist_.empty())
    {
        return false;
    }

    // 获取最久未使用的页面（链表尾部）
    *frame_id = LRUlist_.back();
    // 从哈希表和链表中删除该页面
    LRUhash_.erase(*frame_id);
    LRUlist_.pop_back();

    return true;
}

/**
 * @description: 固定指定的frame，即该页面无法被淘汰
 * @param {frame_id_t} frame_id 需要固定的frame的id
 * @note: 实现思路：
 *       1. 在LRUhash_中查找该页面
 *       2. 如果找到，从LRUlist_中删除该页面
 *       3. 同时从LRUhash_中删除对应记录
 */
void LRUReplacer::pin(frame_id_t frame_id)
{
    std::scoped_lock lock{latch_};

    // 查找该页面是否在可替换列表中
    auto it = LRUhash_.find(frame_id);
    if (it != LRUhash_.end())
    {
        // 从链表中删除
        LRUlist_.erase(it->second);
        // 从哈希表中删除
        LRUhash_.erase(it);
    }
}

/**
 * @description: 取消固定一个frame，代表该页面可以被淘汰
 * @param {frame_id_t} frame_id 取消固定的frame的id
 * @note: 实现思路：
 *       1. 检查该页面是否已经在可替换列表中
 *       2. 如果不在，将其添加到LRUlist_头部（最近使用）
 *       3. 在LRUhash_中记录其位置
 */
void LRUReplacer::unpin(frame_id_t frame_id)
{
    std::scoped_lock lock{latch_};

    // 如果该页面已经在可替换列表中，则不需要重复添加
    if (LRUhash_.find(frame_id) != LRUhash_.end())
    {
        return;
    }

    // 将页面添加到链表头部（最近使用）
    LRUlist_.push_front(frame_id);
    // 在哈希表中记录其位置
    LRUhash_[frame_id] = LRUlist_.begin();
}

/**
 * @description: 获取当前replacer中可以被淘汰的页面数量
 * @return {size_t} 返回当前可被淘汰的页面数量
 */
size_t LRUReplacer::Size() { return LRUlist_.size(); }
