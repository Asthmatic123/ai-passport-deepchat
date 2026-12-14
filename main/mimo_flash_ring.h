// main/mimo_flash_ring.h —— MiMo TTS flash jitter ring 纯逻辑(可 host 测)。
// 逻辑地址单调递增;物理地址按 capacity 回绕。写侧负责按 4KB sector 前瞻擦除,
// 读侧只读已写区域。capacity 必须是 sector 整数倍。
#ifndef MIMO_FLASH_RING_H
#define MIMO_FLASH_RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*mimo_fr_erase_t)(void *arg, uint32_t phys_off);
typedef bool (*mimo_fr_write_t)(void *arg, uint32_t phys_off, const uint8_t *data, size_t len);
typedef bool (*mimo_fr_read_t)(void *arg, uint32_t phys_off, uint8_t *dst, size_t len);

typedef struct {
    void *io_arg;
    mimo_fr_erase_t erase;
    mimo_fr_write_t write;
    mimo_fr_read_t read;
    uint32_t capacity;
    uint32_t sector;
    volatile uint32_t wpos; // 逻辑写位置(单调;仅网络生产者写)
    volatile uint32_t rpos; // 逻辑读位置(单调;仅 audio 消费者写)
    uint32_t erase_seq;     // 已擦的逻辑 sector 数(仅生产者写)
    bool io_error;
} mimo_flash_ring_t;

static inline void mimo_fr_init(mimo_flash_ring_t *r, void *io_arg,
                                mimo_fr_erase_t erase, mimo_fr_write_t write, mimo_fr_read_t read,
                                uint32_t capacity, uint32_t sector) {
    r->io_arg = io_arg;
    r->erase = erase;
    r->write = write;
    r->read = read;
    r->capacity = capacity;
    r->sector = sector;
    r->wpos = r->rpos = r->erase_seq = 0;
    r->io_error = false;
}

static inline void mimo_fr_reset_positions(mimo_flash_ring_t *r) {
    r->wpos = r->rpos = r->erase_seq = 0;
    r->io_error = false;
}

static inline size_t mimo_fr_avail(const mimo_flash_ring_t *r) {
    return (size_t)(r->wpos - r->rpos);
}

static inline size_t mimo_fr_space(const mimo_flash_ring_t *r) {
    // sector 擦除粒度决定不能用满最后一扇:回绕擦一扇时,扇尾可能还有未读字节。
    // 因止写侧可用容量为 capacity - sector;384KB 环只损失 4KB,换正确性。
    if (r->capacity <= r->sector) return 0;
    size_t usable = (size_t)r->capacity - r->sector;
    size_t used = mimo_fr_avail(r);
    return used < usable ? usable - used : 0;
}

// 写到空间不足为止,返回已写字节数。任何 erase/write 失败置 io_error。
static inline size_t mimo_fr_write(mimo_flash_ring_t *r, const uint8_t *data, size_t len) {
    if (r->io_error) return 0;
    size_t space = mimo_fr_space(r);
    if (len > space) len = space;
    if (!len) return 0;

    // erase_seq 是逻辑 sector 序号;写到哪里就前瞻擦到哪里。回绕后同一物理段会被重新擦。
    uint32_t end = r->wpos + (uint32_t)len;
    const uint32_t nsec = r->capacity / r->sector;
    while ((uint64_t)r->erase_seq * r->sector < end) {
        uint32_t phys = (r->erase_seq % nsec) * r->sector;
        if (!r->erase(r->io_arg, phys)) {
            r->io_error = true;
            return 0;
        }
        r->erase_seq++;
    }

    size_t done = 0;
    while (done < len) {
        uint32_t phys = r->wpos % r->capacity;
        size_t contiguous = r->capacity - phys;
        size_t n = len - done;
        if (n > contiguous) n = contiguous;
        if (!r->write(r->io_arg, phys, data + done, n)) {
            r->io_error = true;
            break;
        }
        r->wpos += (uint32_t)n;
        done += n;
    }
    return done;
}

// 读出已有数据,至多 len;允许跨物理末尾 wrap。返回读取字节数。
static inline size_t mimo_fr_read(mimo_flash_ring_t *r, uint8_t *dst, size_t len) {
    if (r->io_error) return 0;
    size_t avail = mimo_fr_avail(r);
    if (len > avail) len = avail;
    size_t done = 0;
    while (done < len) {
        uint32_t phys = r->rpos % r->capacity;
        size_t contiguous = r->capacity - phys;
        size_t n = len - done;
        if (n > contiguous) n = contiguous;
        if (!r->read(r->io_arg, phys, dst + done, n)) {
            r->io_error = true;
            break;
        }
        r->rpos += (uint32_t)n;
        done += n;
    }
    return done;
}

#endif // MIMO_FLASH_RING_H
