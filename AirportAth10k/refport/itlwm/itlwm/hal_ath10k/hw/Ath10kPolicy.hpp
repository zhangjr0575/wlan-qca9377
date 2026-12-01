#pragma once

#include <IOKit/IOTypes.h>

#include "Ath10kHtt.hpp"

// 与设备无关的纯逻辑：TX 在途判定 / 状态队列 / CE 索引 / RX 环回收。
//
// 为什么单独抽出来：这些判定是过去几轮真机故障的直接来源，而它们**不需要硬件**
// 就能验证。抽成纯函数后，`tests/ath10k-policy-selftest.cpp` 可以在主机上跑
// 数万次场景（含乱序完成、超时、队列溢出、索引回绕），不必反复重启真机。
//
// 语义参考 itlwm：
//   - `_iwm_start_task()`：发送只提交，不等完成；`if_timer=1` 交给 watchdog；
//   - `iwm_watchdog()`：超时不再等待，直接回收（`iwm_ampdu_txq_advance` 的
//     "missed Tx completion" 分支会强行推进 ring 并 `iwm_txd_done`）；
//   - `iwm_newstate()`：状态迁移只入队，由 `newstate_task` 串行执行。
namespace Ath10k {

// ---------------------------------------------------------------------------
// TX descriptor id：提交前 +1，模 1056（固件配置的 TX desc 数量）
// ---------------------------------------------------------------------------
static constexpr UInt16 kTxIdModulus = 1056;

inline UInt16 nextTxId(UInt16 current)
{
    return static_cast<UInt16>((static_cast<UInt32>(current) + 1u) % kTxIdModulus);
}

// 单在途 TX 的状态（管理帧与数据帧共用一条路径）。
struct TxSlot {
    bool   owned = false;      // 是否有帧在途
    UInt16 id = 0;             // 在途 descriptor id
    UInt8  kind = 0;           // 0 = 数据，1 = 管理
    UInt32 retries = 0;        // 已异步重发次数（只对管理帧有意义）
};

// 完成事件是否属于当前在途帧。
// itlwm（iwm/iwn）在 RX 路径上同样要求 id 精确匹配；不匹配只计数，不改状态。
inline bool txCompletionMatches(const TxSlot &s, UInt16 reported)
{
    return s.owned && reported == s.id;
}

// 是否已超过回收预算（itlwm 用每队列计数器，这里用毫秒预算，语义一致）。
inline bool txShouldReclaim(const TxSlot &s, UInt32 ageMs, UInt32 budgetMs)
{
    return s.owned && ageMs >= budgetMs;
}

// 管理帧才允许重发；数据帧重发会破坏 802.11 序列号语义，交给上层协议处理。
inline bool txRetryAllowed(const TxSlot &s, UInt32 maxRetries)
{
    return s.owned && s.kind == 1 && s.retries < maxRetries;
}

// ---------------------------------------------------------------------------
// newstate 队列：有界、FIFO、满则丢最旧（保证最新状态一定能执行）
// ---------------------------------------------------------------------------
struct NewStateItem {
    int nstate = 0;
    int arg = 0;
};

class NewStateQueue {
public:
    static constexpr UInt32 kCapacity = 4;

    bool push(int nstate, int arg)
    {
        if (count_ >= kCapacity) {
            head_ = (head_ + 1) % kCapacity;   // 丢最旧
            --count_;
            ++drops_;
        }
        items_[tail_].nstate = nstate;
        items_[tail_].arg = arg;
        tail_ = (tail_ + 1) % kCapacity;
        ++count_;
        return true;
    }

    bool pop(NewStateItem &out)
    {
        if (!count_)
            return false;
        out = items_[head_];
        head_ = (head_ + 1) % kCapacity;
        --count_;
        return true;
    }

    void clear() { head_ = tail_ = count_ = 0; }

    UInt32 count() const { return count_; }
    UInt32 drops() const { return drops_; }

private:
    NewStateItem items_[kCapacity]{};
    UInt32 head_ = 0, tail_ = 0, count_ = 0, drops_ = 0;
};

// ---------------------------------------------------------------------------
// CE 源环索引
//
// CE 的 current_src_read 是**自由计数**（Linux ath10k 一律先取模再比较），
// 固件还会自己改写它。r2 之前的"原始值直接相等"判定就是真机卡死的根因之一。
// ---------------------------------------------------------------------------
inline bool ceIndexMatches(UInt32 rawValue, UInt32 expected, UInt32 entries)
{
    if (!entries || (entries & (entries - 1)))
        return false;                       // 只支持 2 的幂
    return (rawValue & (entries - 1)) == (expected & (entries - 1));
}

enum class CeSyncAction {
    Submit,     // 写 == 读（取模后），可以直接提交
    Resync,     // 写 != 读，但账本说没有在途命令 → 以设备读索引为新的写位置
    Blocked,    // 写 != 读，且账本说仍有在途命令 → 拒绝提交（防踩掉在途描述符）
};

inline CeSyncAction ceSyncDecision(UInt32 srcWrite, UInt32 srcRead, UInt32 entries,
                                   bool ledgerInFlight, UInt32 &slot)
{
    slot = 0;
    if (!entries || (entries & (entries - 1)))
        return CeSyncAction::Blocked;
    const UInt32 mask = entries - 1;
    const UInt32 w = srcWrite & mask;
    const UInt32 r = srcRead & mask;
    if (w == r) {
        slot = w;
        return CeSyncAction::Submit;
    }
    if (!ledgerInFlight) {
        slot = r;
        return CeSyncAction::Resync;
    }
    return CeSyncAction::Blocked;
}

// ---------------------------------------------------------------------------
// HTT RX 环回收
// ---------------------------------------------------------------------------
static constexpr UInt32 kHttRxRingMask = kHTTRingEntries - 1u;

inline UInt32 httRxSlot(UInt32 index) { return index & kHttRxRingMask; }

// 由 DMA 地址反查缓冲 id：必须落在池内、按 bufferBytes 对齐、且 id < posted。
// 任何一条不满足都视为非法指示（丢弃并计数），不允许越界索引。
inline bool httRxBufferId(UInt64 address, UInt64 poolBase, UInt32 posted,
                          UInt32 &id)
{
    id = 0;
    if (address < poolBase)
        return false;
    const UInt64 delta = address - poolBase;
    if (delta % kHTTRxBufferBytes)
        return false;
    const UInt64 candidate = delta / kHTTRxBufferBytes;
    if (candidate >= posted)
        return false;
    id = static_cast<UInt32>(candidate);
    return true;
}

// ---------------------------------------------------------------------------
// 数据帧解析辅助
// ---------------------------------------------------------------------------

// 802.11 数据帧的实际 MAC 头长度。
// 固件有时保留 QoS 位却剥掉 QoS Control 两字节（参考实现同样用 LLC 特征反推），
// 按 26 字节解析会让 LLC/SNAP 与 EAPOL 整体错位。
inline UInt32 dataHeaderBytes(const UInt8 *frame, UInt32 length)
{
    if (!frame || length < 24)
        return 24;
    if (!(frame[0] & 0x80))                 // 非 QoS
        return 24;
    if (length >= 27 && frame[24] == 0xaa && frame[25] == 0xaa && frame[26] == 0x03)
        return 24;                          // QoS 位在，QoS Control 已被剥离
    return 26;
}

// EAPOL（LLC/SNAP: AA AA 03 00 00 00 88 8E）——四步握手唯一的观察点。
inline bool isEapolFrame(const UInt8 *frame, UInt32 length)
{
    if (!frame || length < 32)
        return false;
    if ((frame[0] & 0x0c) != 0x08)          // 必须是 data 帧
        return false;
    const UInt32 hdr = dataHeaderBytes(frame, length);
    if (length < hdr + 8)
        return false;
    const UInt8 *llc = frame + hdr;
    if (llc[0] != 0xaa || llc[1] != 0xaa || llc[2] != 3 ||
        llc[3] != 0 || llc[4] != 0 || (llc[5] != 0 && llc[5] != 0xf8))
        return false;
    return llc[6] == 0x88 && llc[7] == 0x8e;
}

// M1d121：QCA9377 固件解密后通常把 Protected 位清零。PTK 安装后，
// 非 EAPOL 的数据帧必须由驱动补 IEEE80211_RXI_HWDEC，net80211 才会
// 按"硬件已解密"接受（Protected=0 时认为 IV 已被硬件剥掉）。
inline bool rxNeedsHwdecFlag(bool management, bool eapol, bool keyPairInstalled)
{
    return !management && !eapol && keyPairInstalled;
}

// ---------------------------------------------------------------------------
// 关联请求的 Privacy 能力位（0x0010）
//
// net80211 的 ieee80211_add_capinfo() 只在 HOSTAP 模式下设置 Privacy：
//     if (ic->ic_opmode == IEEE80211_M_HOSTAP && (ic_flags & (WEPON|RSNON)))
//         capinfo |= IEEE80211_CAPINFO_PRIVACY;
// STA 模式下这一位恒为 0。
//
// 而参考实现（Ath10kConnection.hpp:786，同板卡已验证可用）显式设置：
//     htcWriteLE16(f+24, 1 | (ap.capabilities & 0x420) | (secure ? 0x10 : 0))
//
// 未置 Privacy 位的关联请求，WPA/WPA2 AP 普遍静默丢弃（连状态码都不回），
// 表现正是"关联帧已 ACK、AP 零响应"。这里在发送前补上该位。
// ---------------------------------------------------------------------------
inline bool ensureAssocPrivacy(UInt8 *frame, UInt32 length, bool secured)
{
    if (!secured || !frame || length < 26)
        return false;
    if ((frame[0] & 0x0c) != 0)                 // 必须是管理帧
        return false;
    const UInt8 subtype = frame[0] & 0xf0;
    if (subtype != 0x00 && subtype != 0x20)     // assoc / reassoc request
        return false;
    if (frame[24] & 0x10)                       // 已经是 1
        return false;
    frame[24] = static_cast<UInt8>(frame[24] | 0x10);
    return true;
}

// ---------------------------------------------------------------------------
// 数据帧 QoS TID 映射（M1d120）
//
// 参考实现：Ath10kMac/src/kext/Ath10kConnection.hpp:1394-1426
//   txAccessCategory / ethernetPriority / txPriorityTID
//
// 关联请求里已经带了 WMM IE（dd:07 00:50:f2:02），AP 因此把本端当 QoS STA。
// 端口授权后仍发 TID 16（非 QoS）会被 AP 丢弃或无法正确桥接；参考实现在
// portAuthorized 后按 802.1D 优先级映射 TID 0..7，只在授权前/非 WMM 时用 16。
// ---------------------------------------------------------------------------
inline UInt8 txAccessCategory(UInt8 tid)
{
    static const UInt8 ac[] = {0, 1, 1, 0, 2, 2, 3, 3};
    return ac[tid & 7];
}

inline UInt8 ethernetPriority(const UInt8 *p, UInt32 length)
{
    if (!p || length < 14)
        return 0;
    UInt32 offset = 14;
    UInt16 type = static_cast<UInt16>((static_cast<UInt16>(p[12]) << 8) | p[13]);
    UInt8 priority = 0;
    bool tagged = false;
    for (UInt32 tags = 0; tags < 2 && (type == 0x8100 || type == 0x88a8); ++tags) {
        if (length - offset < 4)
            return 0;
        if (!tagged) {
            priority = p[offset] >> 5;
            tagged = true;
        }
        type = static_cast<UInt16>((static_cast<UInt16>(p[offset + 2]) << 8) |
                                   p[offset + 3]);
        offset += 4;
    }
    if (tagged)
        return priority;
    if (type == 0x888e)
        return 7;
    UInt8 dscp = 0;
    if (type == 0x0800 && length - offset >= 20 &&
        (p[offset] >> 4) == 4 && (p[offset] & 15) >= 5 &&
        static_cast<UInt32>(p[offset] & 15) * 4 <= length - offset) {
        dscp = p[offset + 1] >> 2;
    } else if (type == 0x86dd && length - offset >= 40 &&
               (p[offset] >> 4) == 6) {
        dscp = static_cast<UInt8>(((p[offset] & 15) << 2) | (p[offset + 1] >> 6));
    }
    return dscp == 46 ? 6 : static_cast<UInt8>(dscp >> 3);
}

// 返回 16 = 非 QoS；0..7 = QoS TID；255 = 无可用 TID（应丢弃）。
inline UInt8 txPriorityTid(const UInt8 *packet, UInt32 length,
                           bool wmmPresent, bool portAuthorized,
                           const UInt8 wmm[16])
{
    if (!wmmPresent || !portAuthorized)
        return 16;
    UInt8 tid = ethernetPriority(packet, length);
    // 没有 TSPEC admission；按 mac80211/net80211 的 VO→VI→BE→BK 降级链。
    for (UInt32 attempts = 0; attempts < 4; ++attempts) {
        const UInt8 ac = txAccessCategory(tid);
        if (!(wmm[4 * ac] & 16))
            return tid;
        if (ac == 3)
            tid = 5;
        else if (ac == 2)
            tid = 0;
        else if (ac == 0)
            tid = 1;
        else
            return packet && length >= 14 &&
                           packet[12] == 0x88 && packet[13] == 0x8e
                       ? 16
                       : 255;
    }
    return 255;
}

// ---------------------------------------------------------------------------
// HTC trailer 里的信用记录扫描（只统计，不入账）
//
// 参考实现 Ath10kWMI.hpp:157：trailer 记录 id==1 表示信用回报，
// 每条记录 4 字节 {endpoint, count, 0, 0}，len 必须是 4 的倍数。
// 这里只做"有几条记录、属于哪个端点、格式是否合法"的统计，
// 用来区分"根本没收到回报"与"收到了但入账失败"。
// ---------------------------------------------------------------------------
struct CreditTrailerStats {
    UInt32 records = 0;          // id==1 的记录条数
    UInt32 malformed = 0;        // 长度非法/越界的记录
    UInt32 ourEndpoint = 0;      // 端点匹配我们的记录条数
    UInt32 foreignEndpoint = 0;  // 端点不匹配的记录条数
};

inline CreditTrailerStats scanCreditTrailer(const UInt8 *f, UInt32 bytes,
                                            UInt8 ourEndpoint)
{
    CreditTrailerStats st;
    if (!f || bytes < 8)
        return st;
    // 必须用共享常量，不能硬编码：kHTCTrailerPresent = 0x02
    // （Ath10kHTC.hpp:16 与参考实现 Ath10kMac/src/kext/Ath10kHTC.hpp:16 一致）
    if (!(f[1] & 0x02))
        return st;
    const UInt32 payload = static_cast<UInt32>(f[2]) | (static_cast<UInt32>(f[3]) << 8);
    const UInt32 declared = 8u + payload;
    if (declared > bytes)
        return st;
    const UInt32 trailer = f[4];
    if (!trailer || trailer < 4 || trailer > payload)
        return st;
    for (UInt32 p = declared - trailer; p < declared; ) {
        if (declared - p < 4) { ++st.malformed; break; }
        const UInt32 id = f[p];
        const UInt32 len = f[p + 1];
        p += 4;
        if (len > declared - p) { ++st.malformed; break; }
        if (id == 1) {
            if (!len || (len & 3u)) { ++st.malformed; }
            else {
                for (UInt32 i = 0; i + 3 < len; i += 4) {
                    ++st.records;
                    if (f[p + i] == ourEndpoint) ++st.ourEndpoint;
                    else ++st.foreignEndpoint;
                }
            }
        }
        p += len;
    }
    return st;
}

// ---------------------------------------------------------------------------
// WMI 泵的单所有者门（M1d119）
//
// 真机 panic 栈（2026-11-23/24 两次相同）：
//   IODMACommand::segmentOp ← syncFromDevice ← wmiPumpOnce ← runRxPump
//
// RX 泵、扫描/连接 worker、TX service 都会调用 wmiPumpOnce() 访问同一个
// CE2 描述符和 wmiRxBuffer。两个线程同时 repost/synchronize 会破坏
// IODMACommand 的内部段状态，最终在 segmentOp 页故障。
//
// 这里用"单所有者 + 同线程可重入"的门：只有 owner 线程能进入泵；其他线程
// 立即返回（不阻塞，避免与 joinLock 形成 ABBA 死锁），由 owner 继续处理事件。
// 同线程重入是必需的：RX 泵处理 EAPOL → net80211 → ath_set_key →
// wmiSubmitAndReclaim 会在同一线程再次调用泵。
// ---------------------------------------------------------------------------
struct PumpGate {
    UInt64 owner = 0;
    UInt32 depth = 0;
};

inline bool pumpGateEnter(PumpGate &g, UInt64 self)
{
    if (g.depth == 0) {
        g.owner = self;
        g.depth = 1;
        return true;
    }
    if (g.owner == self) {
        ++g.depth;
        return true;
    }
    return false;
}

inline void pumpGateExit(PumpGate &g, UInt64 self)
{
    if (g.depth == 0 || g.owner != self)
        return;
    if (--g.depth == 0)
        g.owner = 0;
}

// ---------------------------------------------------------------------------
// WCL 扫描请求代次：每个系统扫描请求必须有自己的轮数预算。
//
// 真机 2026-11-26 19:36 时间线：定向扫描请求 32 在请求 31 的完成事件被
// WCL 异步清零之前到达，HAL 只看到 ic_wcl_scan_requested 一直为 true，
// scanRequestSeen 的"上升沿"检测把两次请求合并；scanRequestRounds 达到
// kScanMaxRoundsPerReq=2 后 scanTick() 直接返回，新请求只能等 WCL 的
// 20 s 超时。用户点选网络时 macOS 会连续发多次扫描，结果就是 JOIN 永远
// 等不到（真机：wcl-scan-last-status=kIOReturnTimeout、wcl-assoc-reqs=0）。
//
// 参考实现：iwx 每次 newstate(SCAN) 重新发起扫描（ItlIwx.cpp:10977 在
// 扫描完成路径清 ic_wcl_scan_requested），不存在跨请求轮数池。
// 这里给 WCL 请求加显式代次，HAL 看到代次变化就把预算复位。
// ---------------------------------------------------------------------------
struct ScanRequestBudget {
    UInt32 observedGeneration = 0;  // 已处理的 WCL 请求代次
    bool   seen = false;            // 本次请求是否已开始扫描
    UInt32 rounds = 0;              // 本次请求已消耗的扫描轮数
    UInt32 resets = 0;              // 因新代次而复位的次数（诊断）
};

inline void observeScanRequest(ScanRequestBudget &b, UInt32 generation)
{
    if (b.observedGeneration == generation)
        return;
    b.observedGeneration = generation;
    b.seen = false;
    b.rounds = 0;
    ++b.resets;
}

} // namespace Ath10k
