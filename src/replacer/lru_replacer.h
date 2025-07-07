#pragma once

#include <list>
#include <mutex>
#include <vector>
#include <unordered_map>
#include "common/config.h"
#include "replacer/replacer.h"

class LRUReplacer : public Replacer
{
public:
        explicit LRUReplacer(size_t num_pages);
        ~LRUReplacer() = default;

        bool victim_u(frame_id_t *frame_id) override;
        void pin_u(frame_id_t frame_id) override;
        void unpin_u(frame_id_t frame_id) override;
        size_t Size_u() override;

        bool victim(frame_id_t *frame_id);

        void pin(frame_id_t frame_id);

        void unpin(frame_id_t frame_id);

        size_t Size();

private:
        struct Shard
        {
                std::mutex mtx;
                std::list<frame_id_t> lru_list;
                std::unordered_map<frame_id_t, std::list<frame_id_t>::iterator> lru_map;
        };

        static constexpr int SHARD_COUNT = 16;             // 根据CPU核心数调整
        static constexpr int SHARD_MASK = SHARD_COUNT - 1; // 用于快速计算shard索引
        std::vector<Shard> shards_;
        size_t max_size_;
        std::mutex latch_;                                                        // 互斥锁
        std::list<frame_id_t> LRUlist_;                                           // 按加入的时间顺序存放unpinned pages的frame id，首部表示最近被访问          // 最大容量（与缓冲池的容量相同）
        std::unordered_map<frame_id_t, std::list<frame_id_t>::iterator> LRUhash_; // frame_id_t -> unpinned pages的frame id

        inline Shard &get_shard(frame_id_t frame_id)
        {
                return shards_[frame_id & SHARD_MASK];
        }
};