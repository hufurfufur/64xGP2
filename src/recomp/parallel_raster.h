#pragma once

#include "../platform/cpu_affinity.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace gp2::recomp {

enum class DeferredSpanKind : uint8_t {
    AffineOpaqueMasked = 3,
    AffineZTestMasked = 4,
    AffineColorKeyMasked = 6,
    AffineOpaqueUnmasked = 8,
    AffineColorKeyUnmasked = 9,
    AffineShadowMask = 10,
    AffineBgSky = 11,
    BlitOpaquePop = 12,
    BlitZTestPop = 13,
    BlitColorKeyPop = 14,
    SpecularPop = 15,
};

struct DeferredSpanJob {
    DeferredSpanKind kind = DeferredSpanKind::AffineOpaqueMasked;
    int8_t edi_step = 1;
    uint8_t use_mask_tbl = 0;
    uint8_t pad_ = 0;
    uint32_t px_count = 0;
    uint32_t edi = 0;
    uint32_t eax = 0;
    uint32_t ecx = 0;
    uint32_t edx = 0;
    uint32_t ebx = 0;
    uint32_t ebp = 0;
    uint32_t esi = 0;
    uint32_t du_val = 0;
    uint32_t lut_off = 0;
    uint32_t aux0 = 0; // mask_tbl or norm_tbl or pop_arena_offset
    uint32_t aux1 = 0; // diff_tbl
    uint32_t aux2 = 0; // pal_tbl
    uint32_t aux3 = 0; // specx_tbl
    uint32_t aux4 = 0; // specy_tbl
    uint32_t aux5 = 0; // clamp_x
    uint32_t aux6 = 0; // clamp_y
    uint32_t aux7 = 0; // spec_lut
    uint32_t aux8 = 0; // shade_lut
    int32_t  row_y = 0;
    uint32_t pop_offset = 0; // offset into pop_arena_ (in uint32_t elements)
};

// Persistent, low-latency, race-free 2nd-Cortex-A75 worker pool for deterministic
// disjoint-row parallel rasterization & large (>32KB) screen blits/clears.
class ParallelRasterEngine {
public:
    static constexpr uint32_t kMaxBatchJobs = 256u;
    static constexpr uint32_t kPopArenaWords = 131072u; // 512 KB scratch for popped UV words

    ParallelRasterEngine() = default;
    ~ParallelRasterEngine() { Shutdown(); }

    ParallelRasterEngine(const ParallelRasterEngine&) = delete;
    ParallelRasterEngine& operator=(const ParallelRasterEngine&) = delete;

    void Initialize() {
        Shutdown();
        const auto big = gp2::platform::DetectBigCores();
        big_core_count_ = static_cast<int>(big.size());
        secondary_core_ = (big.size() >= 2) ? big[1] : -1;
        has_second_big_core_ = (big.size() >= 2);
        if (!has_second_big_core_) {
            // Single-big-core or unknown topology: safe single-core fallback
            enabled_.store(false, std::memory_order_relaxed);
            return;
        }
        pop_arena_.resize(kPopArenaWords);
        stop_.store(false, std::memory_order_release);
        job_gen_.store(0u, std::memory_order_relaxed);
        done_gen_.store(0u, std::memory_order_relaxed);
        worker_sleeping_.store(false, std::memory_order_relaxed);
        worker_ = std::thread([this]() { WorkerLoop(); });
        enabled_.store(true, std::memory_order_release);
    }

    void Shutdown() {
        enabled_.store(false, std::memory_order_release);
        if (worker_.joinable()) {
            {
                std::lock_guard<std::mutex> lk(cv_mtx_);
                stop_.store(true, std::memory_order_release);
            }
            cv_.notify_one();
            worker_.join();
        }
        batch_count_ = 0;
        batch_total_px_ = 0;
        pop_arena_used_ = 0;
    }

    void SetEnabled(bool on) {
        enabled_.store(on && has_second_big_core_ && worker_.joinable(), std::memory_order_release);
    }
    bool is_enabled() const { return enabled_.load(std::memory_order_acquire); }
    int big_core_count() const { return big_core_count_; }
    int secondary_core() const { return secondary_core_; }
    bool has_pending_batch() const { return batch_count_ > 0u; }

    // Deterministic parallel disjoint-half memcpy (>= 32 KB, strictly non-overlapping!)
    void ParallelMemcpy(uint8_t* dst, const uint8_t* src, uint32_t bytes) {
        if (!is_enabled() || bytes < 32768u || (dst < src + bytes && src < dst + bytes)) {
            std::memcpy(dst, src, bytes);
            return;
        }
        const uint32_t half = (bytes >> 1) & ~63u;
        active_task_kind_ = TaskKind::Memcpy;
        copy_dst_ = dst + half;
        copy_src_ = src + half;
        copy_bytes_ = bytes - half;
        const uint64_t g = DispatchWorker();
        std::memcpy(dst, src, half);
        WaitWorker(g);
    }

    // Deterministic parallel disjoint-half memset (>= 32 KB)
    void ParallelMemset(uint8_t* dst, uint8_t val, uint32_t bytes) {
        if (!is_enabled() || bytes < 32768u) {
            std::memset(dst, val, bytes);
            return;
        }
        const uint32_t half = (bytes >> 1) & ~63u;
        active_task_kind_ = TaskKind::Memset;
        copy_dst_ = dst + half;
        fill_val_ = val;
        copy_bytes_ = bytes - half;
        const uint64_t g = DispatchWorker();
        std::memset(dst, val, half);
        WaitWorker(g);
    }

    // Check whether a new span [lo_edi..hi_edi] is strictly disjoint from all queued spans.
    // GP2 polygons scan monotonically top-down or bottom-up, so this takes 2 comparisons!
    bool CanAppendDisjoint(uint32_t lo_edi, uint32_t hi_edi, uint32_t pop_words_needed) const {
        if (batch_count_ >= kMaxBatchJobs) return false;
        if (pop_arena_used_ + pop_words_needed > kPopArenaWords) return false;
        if (batch_count_ == 0u) return true;
        if (hi_edi < batch_lo_edi_ || lo_edi > batch_hi_edi_) return true;
        // Fallback linear check only when out-of-order within bounding box (rare)
        for (uint32_t i = 0; i < batch_count_; ++i) {
            if (!(hi_edi < job_lo_[i] || lo_edi > job_hi_[i])) return false;
        }
        return true;
    }

    uint32_t AllocPopSlice(const uint8_t* src_stack, uint32_t words) {
        const uint32_t off = pop_arena_used_;
        std::memcpy(pop_arena_.data() + off, src_stack, static_cast<size_t>(words) * 4u);
        pop_arena_used_ += words;
        return off;
    }

    void AppendJob(const DeferredSpanJob& job, uint32_t lo_edi, uint32_t hi_edi) {
        if (batch_count_ == 0u) {
            batch_lo_edi_ = lo_edi;
            batch_hi_edi_ = hi_edi;
        } else {
            if (lo_edi < batch_lo_edi_) batch_lo_edi_ = lo_edi;
            if (hi_edi > batch_hi_edi_) batch_hi_edi_ = hi_edi;
        }
        job_lo_[batch_count_] = lo_edi;
        job_hi_[batch_count_] = hi_edi;
        jobs_[batch_count_++] = job;
        batch_total_px_ += job.px_count;
    }

    // Executes all queued disjoint-row spans — splitting 50/50 across 2 Cortex-A75 cores when
    // worth parallelizing (>= 6 spans & >= 1536 pixels), otherwise inline on Core 1!
    // Guaranteed 100% bit-for-bit identical to single-core execution because every job writes
    // to a strictly disjoint destination address range and reads only read-only texture/LUT memory.
    void FlushBatch(uint8_t* mem, uint32_t mem_size) {
        const uint32_t n = batch_count_;
        if (n == 0u) return;
        const uint32_t tot_px = batch_total_px_;
        batch_count_ = 0u;
        batch_total_px_ = 0u;
        pop_arena_used_ = 0u;

        if (!is_enabled() || n < 6u || tot_px < 1536u) {
            ExecuteRange(mem, mem_size, 0u, n);
            return;
        }

        // Balance workload 50/50 by pixel count across Core 1 [0..split) and Core 2 [split..n)
        const uint32_t half_px = tot_px >> 1;
        uint32_t acc = 0;
        uint32_t split = 1u;
        for (uint32_t i = 0; i + 1u < n; ++i) {
            acc += jobs_[i].px_count;
            split = i + 1u;
            if (acc >= half_px) break;
        }

        active_task_kind_ = TaskKind::SpanBatch;
        batch_mem_ = mem;
        batch_mem_size_ = mem_size;
        worker_start_ = split;
        worker_end_ = n;
        const uint64_t g = DispatchWorker();
        ExecuteRange(mem, mem_size, 0u, split);
        WaitWorker(g);
    }

    static inline void ExecuteJob(uint8_t* __restrict mem, uint32_t mem_size,
                                  const uint32_t* __restrict pop_arena,
                                  const DeferredSpanJob& j) {
        switch (j.kind) {
            case DeferredSpanKind::AffineOpaqueMasked: {
                const uint8_t* __restrict tex_base = mem + j.esi;
                const uint8_t* __restrict lut_row = mem + j.lut_off;
                uint32_t eax = j.eax, edx = j.edx, ebx = j.ebx, edi = j.edi;
                const uint32_t du = j.du_val, ebp = j.ebp;
                const int32_t step = j.edi_step;
                for (uint32_t k = 0; k < j.px_count; ++k) {
                    uint32_t new_eax = eax + du;
                    uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                    uint8_t bl = static_cast<uint8_t>((ebx + new_eax + cf1) & 0xFFu);
                    uint32_t new_edx = edx + ebp;
                    uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                    uint8_t bh = static_cast<uint8_t>((((ebx >> 8) + (new_eax >> 8) + cf2)) & 0xFFu);
                    ebx = ((static_cast<uint32_t>(bh) << 8) | bl) & new_edx;
                    eax = new_eax;
                    edx = new_edx;
                    edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + step);
                    mem[edi] = lut_row[tex_base[ebx]];
                }
                break;
            }
            case DeferredSpanKind::AffineColorKeyMasked: {
                const uint8_t* __restrict tex_base = mem + j.esi;
                const uint8_t* __restrict lut_row = mem + j.lut_off;
                uint32_t eax = j.eax, edx = j.edx, ebx = j.ebx, edi = j.edi;
                const uint32_t du = j.du_val, ebp = j.ebp;
                const int32_t step = j.edi_step;
                for (uint32_t k = 0; k < j.px_count; ++k) {
                    uint32_t new_eax = eax + du;
                    uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                    uint8_t bl = static_cast<uint8_t>((ebx + new_eax + cf1) & 0xFFu);
                    uint32_t new_edx = edx + ebp;
                    uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                    uint8_t bh = static_cast<uint8_t>((((ebx >> 8) + (new_eax >> 8) + cf2)) & 0xFFu);
                    ebx = ((static_cast<uint32_t>(bh) << 8) | bl) & new_edx;
                    eax = new_eax;
                    edx = new_edx;
                    edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + step);
                    uint8_t cl = lut_row[tex_base[ebx]];
                    if (cl != 0u) mem[edi] = cl;
                }
                break;
            }
            case DeferredSpanKind::AffineZTestMasked: {
                const uint8_t* __restrict tex_base = mem + j.esi;
                const uint8_t* __restrict lut_row = mem + j.lut_off;
                uint32_t eax = j.eax, edx = j.edx, ebx = j.ebx, edi = j.edi;
                const uint32_t du = j.du_val, ebp = j.ebp;
                const int32_t step = j.edi_step;
                for (uint32_t k = 0; k < j.px_count; ++k) {
                    uint32_t new_eax = eax + du;
                    uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                    uint8_t bl = static_cast<uint8_t>((ebx + new_eax + cf1) & 0xFFu);
                    uint32_t new_edx = edx + ebp;
                    uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                    uint8_t bh = static_cast<uint8_t>((((ebx >> 8) + (new_eax >> 8) + cf2)) & 0xFFu);
                    uint32_t step_ebx = (static_cast<uint32_t>(bh) << 8) | bl;
                    if (mem[edi] == 0u) {
                        uint32_t masked_ebx = step_ebx & new_edx;
                        mem[edi] = lut_row[tex_base[masked_ebx]];
                        ebx = masked_ebx;
                    } else {
                        ebx = step_ebx;
                    }
                    eax = new_eax;
                    edx = new_edx;
                    edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + step);
                }
                break;
            }
            case DeferredSpanKind::AffineOpaqueUnmasked:
            case DeferredSpanKind::AffineColorKeyUnmasked: {
                const bool ck = (j.kind == DeferredSpanKind::AffineColorKeyUnmasked);
                const uint8_t* __restrict tex_base = mem + j.esi + (j.ebx & 0xFFFF0000u);
                const uint8_t* __restrict lut_row = mem + j.lut_off;
                uint32_t eax = j.eax, edx = j.edx, edi = j.edi;
                const uint32_t du = j.du_val, ebp = j.ebp;
                const int32_t step = j.edi_step;
                uint8_t bl = static_cast<uint8_t>(j.ebx & 0xFFu);
                uint8_t bh = static_cast<uint8_t>((j.ebx >> 8) & 0xFFu);
                if (!ck) {
                    for (uint32_t k = 0; k < j.px_count; ++k) {
                        uint32_t new_eax = eax + du;
                        uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                        bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                        uint32_t new_edx = edx + ebp;
                        uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                        bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                        eax = new_eax; edx = new_edx;
                        edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + step);
                        mem[edi] = lut_row[tex_base[(static_cast<uint32_t>(bh) << 8) | bl]];
                    }
                } else {
                    for (uint32_t k = 0; k < j.px_count; ++k) {
                        uint32_t new_eax = eax + du;
                        uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                        bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                        uint32_t new_edx = edx + ebp;
                        uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                        bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                        eax = new_eax; edx = new_edx;
                        edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + step);
                        uint8_t cl = lut_row[tex_base[(static_cast<uint32_t>(bh) << 8) | bl]];
                        if (cl != 0u) mem[edi] = cl;
                    }
                }
                break;
            }
            case DeferredSpanKind::AffineShadowMask: {
                const uint8_t* __restrict tex_base = mem + j.esi + (j.ebx & 0xFFFF0000u);
                const uint8_t* __restrict lut_row = mem + j.lut_off;
                const uint8_t* __restrict mask_base = mem + j.aux0;
                uint32_t eax = j.eax, edx = j.edx, edi = j.edi;
                const uint32_t du = j.du_val, ebp = j.ebp;
                const int32_t step = j.edi_step;
                uint8_t bl = static_cast<uint8_t>(j.ebx & 0xFFu);
                uint8_t bh = static_cast<uint8_t>((j.ebx >> 8) & 0xFFu);
                if (!j.use_mask_tbl) {
                    for (uint32_t k = 0; k < j.px_count; ++k) {
                        uint32_t new_eax = eax + du;
                        uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                        bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                        uint32_t new_edx = edx + ebp;
                        uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                        bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                        eax = new_eax; edx = new_edx;
                        edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + step);
                        if (tex_base[(static_cast<uint32_t>(bh) << 8) | bl] != 0u) {
                            mem[edi] = lut_row[mem[edi]];
                        }
                    }
                } else {
                    for (uint32_t k = 0; k < j.px_count; ++k) {
                        uint32_t new_eax = eax + du;
                        uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                        bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                        uint32_t new_edx = edx + ebp;
                        uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                        bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                        eax = new_eax; edx = new_edx;
                        edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + step);
                        uint8_t tx = tex_base[(static_cast<uint32_t>(bh) << 8) | bl];
                        if (tx != 0u && mask_base[tx] != 0u) {
                            mem[edi] = lut_row[mem[edi]];
                        }
                    }
                }
                break;
            }
            case DeferredSpanKind::AffineBgSky: {
                const uint8_t* __restrict tex_base = mem + j.esi + (j.ebx & 0xFFFF0000u);
                uint32_t eax = j.eax, edx = j.edx, edi = j.edi;
                const uint32_t ecx = j.ecx, ebp = j.ebp;
                uint8_t bl = static_cast<uint8_t>(j.ebx & 0xFFu);
                uint8_t bh = static_cast<uint8_t>((j.ebx >> 8) & 0xFFu);
                for (uint32_t k = 0; k < j.px_count; ++k) {
                    edi++;
                    uint32_t new_eax = eax + ecx;
                    uint32_t cf1 = (new_eax < eax) ? 1u : 0u;
                    bl = static_cast<uint8_t>(bl + (new_eax & 0xFFu) + cf1);
                    uint32_t new_edx = edx + ebp;
                    uint32_t cf2 = (new_edx < edx) ? 1u : 0u;
                    bh = static_cast<uint8_t>(bh + ((new_eax >> 8) & 0xFFu) + cf2);
                    eax = new_eax; edx = new_edx;
                    if (mem[edi] == 0u) {
                        uint8_t px = tex_base[(static_cast<uint32_t>(bh) << 8) | bl];
                        edx = (edx & 0xFFFFFF00u) | px;
                        mem[edi] = px;
                    }
                }
                break;
            }
            case DeferredSpanKind::BlitOpaquePop:
            case DeferredSpanKind::BlitZTestPop:
            case DeferredSpanKind::BlitColorKeyPop: {
                const uint8_t* __restrict tex_base = mem + j.esi;
                const uint8_t* __restrict lut_base = mem + j.lut_off;
                const uint32_t* __restrict pops = pop_arena + j.pop_offset;
                const uint32_t ebp = j.ebp;
                const uint32_t ecx_top = j.ecx & 0xFFFF0000u;
                const int32_t step = j.edi_step;
                uint32_t edi = j.edi;
                if (j.kind == DeferredSpanKind::BlitOpaquePop) {
                    for (uint32_t k = 0; k < j.px_count; ++k) {
                        edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + step);
                        uint32_t popped = pops[k];
                        uint8_t cl = tex_base[popped & ebp];
                        uint32_t idx = ecx_top | ((popped >> 8) & 0xFF00u) | cl;
                        mem[edi] = lut_base[idx];
                    }
                } else if (j.kind == DeferredSpanKind::BlitZTestPop) {
                    for (uint32_t k = 0; k < j.px_count; ++k) {
                        edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + step);
                        if (mem[edi] == 0u) {
                            uint32_t popped = pops[k];
                            uint8_t cl = tex_base[popped & ebp];
                            uint32_t idx = ecx_top | ((popped >> 8) & 0xFF00u) | cl;
                            mem[edi] = lut_base[idx];
                        }
                    }
                } else {
                    // Color-key with ARM64 NEON batching when forward contiguous!
                    if (step == 1 && j.px_count >= 16u) {
                        uint8_t* __restrict dst_base = mem + edi + 1u;
                        alignas(16) uint8_t tmp[32];
                        uint32_t k = 0;
                        while (k < j.px_count) {
                            uint32_t chunk = std::min<uint32_t>(32u, j.px_count - k);
                            for (uint32_t m = 0; m < chunk; ++m) {
                                uint32_t popped = pops[k + m];
                                uint8_t cl = tex_base[popped & ebp];
                                uint32_t idx = ecx_top | ((popped >> 8) & 0xFF00u) | cl;
                                tmp[m] = lut_base[idx];
                            }
                            uint32_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
                            const uint8x16_t vzero = vdupq_n_u8(0);
                            for (; i + 16u <= chunk; i += 16u) {
                                uint8x16_t vs = vld1q_u8(tmp + i);
                                uint8x16_t vd = vld1q_u8(dst_base + k + i);
                                vst1q_u8(dst_base + k + i, vbslq_u8(vceqq_u8(vs, vzero), vd, vs));
                            }
#endif
                            for (; i < chunk; ++i) {
                                if (tmp[i] != 0u) dst_base[k + i] = tmp[i];
                            }
                            k += chunk;
                        }
                    } else {
                        for (uint32_t k = 0; k < j.px_count; ++k) {
                            edi = static_cast<uint32_t>(static_cast<int32_t>(edi) + step);
                            uint32_t popped = pops[k];
                            uint8_t cl = tex_base[popped & ebp];
                            uint32_t idx = ecx_top | ((popped >> 8) & 0xFF00u) | cl;
                            uint8_t sh = lut_base[idx];
                            if (sh != 0u) mem[edi] = sh;
                        }
                    }
                }
                break;
            }
            case DeferredSpanKind::SpecularPop: {
                const uint32_t* __restrict pops = pop_arena + j.pop_offset;
                const uint8_t* __restrict pal_row = mem + j.aux2 + (j.ecx & 0xFFFFFF00u);
                const uint8_t* __restrict shade_base = mem + j.aux8 + (j.eax & 0xFFFF0000u);
                const uint8_t* __restrict spec_base = mem + j.aux7;
                uint32_t edi = j.edi;
                uint32_t edx = j.edx;
                const uint32_t ebp = j.ebp, esi = j.esi;
                const uint32_t norm_tbl = j.aux0, diff_tbl = j.aux1;
                const uint32_t specx_tbl = j.aux3, specy_tbl = j.aux4;
                const uint32_t clamp_x = j.aux5, clamp_y = j.aux6;
                const int32_t row_y = j.row_y;
                for (uint32_t k = 0; k < j.px_count; ++k) {
                    uint32_t bx = pops[k];
                    edi--;
                    const uint32_t norm_off = norm_tbl + bx * 2u;
                    const uint32_t tex_off = esi + bx;
                    if (__builtin_expect(norm_off + 2u > mem_size || tex_off >= mem_size, 0)) break;
                    uint16_t dx16; std::memcpy(&dx16, mem + norm_off, 2);
                    edx = (edx & 0xFFFF0000u) | dx16;
                    uint8_t cl = mem[tex_off];
                    if (__builtin_expect(diff_tbl + edx >= mem_size || specx_tbl + edx * 4u + 4u > mem_size, 0)) break;
                    uint8_t ah = mem[diff_tbl + edx];
                    uint8_t al = pal_row[cl];
                    int32_t sx; std::memcpy(&sx, mem + specx_tbl + edx * 4u, 4);
                    int32_t bx_s = sx + static_cast<int32_t>(edi) - static_cast<int32_t>(ebp);
                    if (bx_s >= 0) {
                        if (__builtin_expect(specy_tbl + edx * 4u + 4u > mem_size, 0)) break;
                        int32_t sy; std::memcpy(&sy, mem + specy_tbl + edx * 4u, 4);
                        uint32_t cx_a = clamp_x + static_cast<uint32_t>(bx_s);
                        uint32_t cy_a = clamp_y + static_cast<uint32_t>(sy - row_y);
                        if (__builtin_expect(cx_a >= mem_size || cy_a >= mem_size, 0)) break;
                        uint32_t sidx = (static_cast<uint32_t>(mem[cy_a]) << 8) | mem[cx_a];
                        edx = 0u;
                        ah = static_cast<uint8_t>(ah + spec_base[sidx]);
                    }
                    mem[edi] = shade_base[(static_cast<uint32_t>(ah) << 8) | al];
                }
                break;
            }
        }
    }

private:
    enum class TaskKind : uint8_t { None, Memcpy, Memset, SpanBatch };

    static inline void CpuYield() {
#if defined(__aarch64__) || defined(__arm__)
        __asm__ __volatile__("yield" ::: "memory");
#else
        std::this_thread::yield();
#endif
    }

    uint64_t DispatchWorker() {
        const uint64_t next_gen = job_gen_.load(std::memory_order_relaxed) + 1u;
        job_gen_.store(next_gen, std::memory_order_release);
        if (worker_sleeping_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(cv_mtx_);
            cv_.notify_one();
        }
        return next_gen;
    }

    void WaitWorker(uint64_t target_gen) {
        while (done_gen_.load(std::memory_order_acquire) < target_gen) {
            CpuYield();
        }
    }

    void ExecuteRange(uint8_t* mem, uint32_t mem_size, uint32_t start, uint32_t end) {
        const uint32_t* arena = pop_arena_.data();
        for (uint32_t i = start; i < end; ++i) {
            ExecuteJob(mem, mem_size, arena, jobs_[i]);
        }
    }

    void WorkerLoop() {
        if (secondary_core_ >= 0) {
            gp2::platform::PinCurrentThreadToCore(secondary_core_);
        }
        uint64_t seen_gen = 0;
        while (!stop_.load(std::memory_order_acquire)) {
            // Hybrid short spin (~150 us) to keep wakeup latency < 1 us during active 3D rendering,
            // then sleep cleanly on condvar to save power & prevent thermal throttling when idle.
            uint64_t cur = job_gen_.load(std::memory_order_acquire);
            if (cur == seen_gen) {
                bool got_work = false;
                for (int spin = 0; spin < 2400; ++spin) {
                    CpuYield();
                    cur = job_gen_.load(std::memory_order_acquire);
                    if (cur != seen_gen || stop_.load(std::memory_order_acquire)) {
                        got_work = true;
                        break;
                    }
                }
                if (!got_work) {
                    std::unique_lock<std::mutex> lk(cv_mtx_);
                    worker_sleeping_.store(true, std::memory_order_release);
                    cv_.wait(lk, [&]() {
                        return stop_.load(std::memory_order_acquire) ||
                               job_gen_.load(std::memory_order_acquire) != seen_gen;
                    });
                    worker_sleeping_.store(false, std::memory_order_release);
                    cur = job_gen_.load(std::memory_order_acquire);
                }
            }
            if (stop_.load(std::memory_order_acquire)) break;
            if (cur != seen_gen) {
                if (active_task_kind_ == TaskKind::SpanBatch) {
                    ExecuteRange(batch_mem_, batch_mem_size_, worker_start_, worker_end_);
                } else if (active_task_kind_ == TaskKind::Memcpy) {
                    std::memcpy(copy_dst_, copy_src_, copy_bytes_);
                } else if (active_task_kind_ == TaskKind::Memset) {
                    std::memset(copy_dst_, fill_val_, copy_bytes_);
                }
                seen_gen = cur;
                done_gen_.store(seen_gen, std::memory_order_release);
            }
        }
    }

    int big_core_count_ = 0;
    int secondary_core_ = -1;
    bool has_second_big_core_ = false;
    std::atomic<bool> enabled_{false};
    std::atomic<bool> stop_{false};
    std::atomic<bool> worker_sleeping_{false};
    std::atomic<uint64_t> job_gen_{0};
    std::atomic<uint64_t> done_gen_{0};
    std::mutex cv_mtx_;
    std::condition_variable cv_;
    std::thread worker_;

    TaskKind active_task_kind_ = TaskKind::None;
    uint8_t* copy_dst_ = nullptr;
    const uint8_t* copy_src_ = nullptr;
    uint32_t copy_bytes_ = 0;
    uint8_t fill_val_ = 0;

    uint8_t* batch_mem_ = nullptr;
    uint32_t batch_mem_size_ = 0;
    uint32_t worker_start_ = 0;
    uint32_t worker_end_ = 0;

    uint32_t batch_count_ = 0;
    uint32_t batch_total_px_ = 0;
    uint32_t batch_lo_edi_ = 0;
    uint32_t batch_hi_edi_ = 0;
    uint32_t pop_arena_used_ = 0;
    DeferredSpanJob jobs_[kMaxBatchJobs]{};
    uint32_t job_lo_[kMaxBatchJobs]{};
    uint32_t job_hi_[kMaxBatchJobs]{};
    std::vector<uint32_t> pop_arena_;
};

} // namespace gp2::recomp
