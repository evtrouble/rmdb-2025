#include "clock_replacer_final.h"

ClockReplacer_Final::ClockReplacer_Final(size_t num_pages) : shards_(SHARD_COUNT), gen_(rd_())
{
    size_t per_shard = (num_pages + SHARD_COUNT - 1) / SHARD_COUNT;
    for (auto &shard : shards_)
    {
        shard.entries.resize(per_shard);
    }
}

ClockReplacer_Final::Shard &ClockReplacer_Final::get_shard(frame_id_t frame_id)
{
    return shards_[get_shard_index(frame_id)];
}

inline size_t ClockReplacer_Final::get_shard_index(frame_id_t frame_id) const
{
    return static_cast<size_t>(frame_id) & (SHARD_COUNT - 1);
}

inline size_t ClockReplacer_Final::get_entry_index(frame_id_t frame_id, size_t shard_size) const
{
    return static_cast<size_t>(frame_id) / SHARD_COUNT % shard_size;
}

bool ClockReplacer_Final::victim(frame_id_t *frame_id)
{
    // 随机起始分片，避免总是从第一个分片开始
    std::uniform_int_distribution<int> dist(0, SHARD_COUNT - 1);
    int start_shard = dist(gen_);
    
    for (int round = 0; round < 2; round++)
    {
        for (int i = 0; i < SHARD_COUNT; i++)
        {
            int shard_idx = (start_shard + i) % SHARD_COUNT;
            auto &shard = shards_[shard_idx];
            
            // 快速检查：如果分片为空，跳过
            if (shard.num_entries.load(std::memory_order_relaxed) == 0)
                continue;
                
            std::lock_guard guard(shard.mtx);
            // 双重检查：获取锁后再次确认
            if (shard.num_entries.load(std::memory_order_relaxed) == 0)
                continue;

            size_t start_pos = shard.clock_hand;
            size_t entries_size = shard.entries.size();
            
            do
            {
                size_t idx = shard.clock_hand;
                if (shard.entries[idx].in_replacer)
                {
                    if (shard.entries[idx].ref)
                    {
                        shard.entries[idx].ref = false; // 引用位清零
                    }
                    else
                    {
                        // 找到可替换页面
                        *frame_id = static_cast<frame_id_t>(idx + shard_idx * entries_size);
                        shard.entries[idx].in_replacer = false;
                        shard.num_entries.fetch_sub(1, std::memory_order_relaxed);

                        // 优化时钟指针更新
                        shard.clock_hand = (idx + 1) % entries_size;
                        return true;
                    }
                }
                shard.clock_hand = (shard.clock_hand + 1) % entries_size;
            } while (shard.clock_hand != start_pos);
        }
    }
    return false;
}

void ClockReplacer_Final::pin(frame_id_t frame_id)
{
    auto &shard = get_shard(frame_id);
    std::lock_guard guard(shard.mtx);
    size_t idx = get_entry_index(frame_id, shard.entries.size());
    if (shard.entries[idx].in_replacer)
    {
        shard.entries[idx].in_replacer = false;
        shard.num_entries.fetch_sub(1, std::memory_order_relaxed);
    }
}

void ClockReplacer_Final::unpin(frame_id_t frame_id)
{
    auto &shard = get_shard(frame_id);
    std::lock_guard guard(shard.mtx);
    size_t idx = get_entry_index(frame_id, shard.entries.size());
    if (!shard.entries[idx].in_replacer)
    {
        shard.entries[idx].in_replacer = true;
        shard.entries[idx].ref = true; // 初始设置引用位为1
        shard.num_entries.fetch_add(1, std::memory_order_relaxed);
    }
}

size_t ClockReplacer_Final::Size()
{
    size_t total = 0;
    for (const auto &shard : shards_)
    {
        total += shard.num_entries.load(std::memory_order_relaxed);
    }
    return total;
}