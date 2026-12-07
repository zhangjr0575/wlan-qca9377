/*
 * Ath10kHal.hpp
 *
 * QCA9377 (ath10k) 原生 WiFi 的 net80211 HAL。
 *
 * 里程碑进度：
 *   - M0   ✅ 走通骨架：net80211 附着 + 原生 Wi-Fi 接口可见
 *   - M0.1a ✅ 硬件探测：BAR0 映射 + 芯片 ID/版本识别（只读，无固件操作）
 *   - M0.1b ✅ 目标唤醒 + 冷复位 + 芯片 ID 复读
 *   - M0.1c ✅ CE ring / 热复位 / BMI（board + OTP + 固件）/ HTC READY
 *   - M1-a  ✅ HTC 服务建立（HTT + WMI 端点）
 *   - M1-b1 ✅ WMI bootstrap（SERVICE_AVAILABLE + SERVICE_READY）
 *   - M1-b2 🔄 WMI INIT + host memory + vdev create + 真实 MAC
 *   - M1-c~M4 ⏳ 扫描 / 连接 / Apple RSN / 打磨
 *
 * 设计约束：
 *   - 硬件层复用 Ath10kMac 已验证的独立工具类（hw/ 目录，零改动）；
 *   - 所有日志使用 IOLog（而非 itlwm 的 XYLog/kprintf），确保能进 unified log；
 *   - 关键状态通过 setProperty 发布到 ioreg，便于无日志时验证；
 *   - M0.1a 阶段只做只读探测，绝不写硬件寄存器，避免 panic。
 */

#ifndef Ath10kHal_hpp
#define Ath10kHal_hpp

#include <compat.h>
#include <IOKit/IOLocks.h>

#include <HAL/ItlHalService.hpp>
#include <HAL/ItlDriverInfo.hpp>
#include <HAL/ItlDriverController.hpp>

// 复用的 Ath10kMac 硬件层（自包含，仅依赖 IOKit）
#include "hw/Ath10kHw.hpp"
#include "hw/Ath10kTarget.hpp"
#include "hw/Ath10kRegisterIO.hpp"
// M0.1c 预备：CE / DMA 复用层（本里程碑开始接入）
#include "hw/Ath10kCE.hpp"
#include "hw/Ath10kCERing.hpp"
#include "hw/Ath10kBMI.hpp"
#include "hw/Ath10kPLL.hpp"
#include "hw/Ath10kBoot.hpp"
#include "hw/Ath10kWmiTlv.hpp"
#include "hw/Ath10kWmiScan.hpp"
#include "hw/Ath10kWmiConnect.hpp"   // M1-d：连接命令 + HTT TX 描述符
#include "hw/Ath10kPolicy.hpp"      // TX/队列/索引的纯逻辑（可离线自测）
#include "hw/Ath10kHtt.hpp"
#include "Ath10kRxOwnership.hpp"
#include "Ath10kPeerMap.hpp"
#include "hw/Ath10kPsk.hpp"    // M1d87：自测连接用的 PBKDF2-SHA1
// payload 声明（仅类型；14 MB 的二进制数组只在 Ath10kHal.cpp 中编译一次）
#include "payload/Ath10kPayloadProfile.hpp"

class Ath10kHal : public ItlHalService, ItlDriverInfo, ItlDriverController {
    OSDeclareDefaultStructors(Ath10kHal)

public:
    // ---- ItlHalService ----
    virtual bool attach(IOPCIDevice *device) override;
    virtual void detach(IOPCIDevice *device) override;
    virtual IOReturn enable(IONetworkInterface *netif) override;
    virtual IOReturn disable(IONetworkInterface *netif) override;
    virtual struct ieee80211com *get80211Controller() override;
    virtual ItlDriverInfo *getDriverInfo() override;
    virtual ItlDriverController *getDriverController() override;
    void free() override;

    // ---- 板卡匹配（QCA9377: PCI 168c:0042）----
    static bool ath10k_match(IOPCIDevice *device);

    // ---- ItlDriverInfo ----
    virtual const char *getFirmwareVersion() override;
    virtual int16_t getBSSNoise() override;
    virtual bool is5GBandSupport() override;
    virtual int getTxNSS() override;
    virtual const char *getFirmwareName() override;
    virtual UInt32 supportedFeatures() override;
    virtual const char *getFirmwareCountryCode() override;
    virtual uint32_t getTxQueueSize() override;

    // ---- ItlDriverController ----
    virtual void clearScanningFlags() override;
    virtual IOReturn setMulticastList(IOEthernetAddress *addr, int count) override;

    void releaseAll();

private:
    // 用静态信道表填充 ic_channels（M1 后由固件/board data 精化）
    void initChannelMap();

    // ===== M0.1a 硬件探测（只读）=====
    // 映射 BAR0 并读取芯片标识。返回 false 不影响接口发布，仅记录原因。
    bool probeHardware();
    // 把探测结果写入控制器属性，便于 ioreg 验证
    void publishHardwareProperties();

    // ===== M0.1b 目标唤醒与冷复位 =====
    // 关闭 PCIe ASPM（复位窗口内链路不稳会导致唤醒失败）
    bool disableASPM();
    void restoreASPM();
    // 断言 SOC_WAKE 并轮询 RTC_STATE 直到 RTC_STATE_V_ON
    bool wakeTarget();
    // 运行期"确保 target 醒着"：RTC_STATE 不是 ON 就重新断言 SOC_WAKE。
    // M1-c3 真机教训：bring-up 结束就 releaseTargetWake() 会让 SOC 睡下去，
    // 之后任何 CE 寄存器读都返回 0xDEADBEEF（Linux 是 power_up 后一直保持断言）。
    bool ensureTargetAwake(const char *stage);
    void releaseTargetWake();
    // 冷复位：拉高/拉低 SOC_GLOBAL_RESET
    bool coldResetTarget();
    // detach 前将 target 保持在 SOC_GLOBAL_RESET 中，阻断固件 DMA。
    bool quiesceTargetForTeardown();
    // 读取 SOC_CHIP_ID；返回 false 表示不可读
    bool readChipIdValue(UInt32 &value);
    // 判断读到的是否为哨兵值（芯片未就绪）
    static bool isChipIdSentinel(UInt32 value);

    // ===== M0.1c-1 CE ring DMA 分配与管道编程 =====
    bool allocateCERings();
    void releaseCERings();
    bool initOneCopyEnginePipe(UInt32 ceId, const char *stage);
    bool initCopyEnginePipes(const char *stage);
    bool verifyCopyEnginePipe(UInt32 ceId, const Ath10k::CESnapshot &snap) const;
    bool deinitOneCopyEnginePipe(UInt32 ceId);
    bool deinitCopyEnginePipes(const char *stage);

    // ===== M0.1c-3 CE7 诊断通道（向 target 读写内存）=====
    // target 地址 → CE7 诊断窗口地址（依赖 CORE_CTRL 的 window 字段）
    bool targetCpuToCEAddress(UInt32 targetAddress, UInt32 &ceAddress);
    // 经 CE7 从 target 内存读 nbytes 字节（4 字节对齐，<= 2048）
    bool ce7DiagnosticRead(UInt32 targetAddress, void *outData, UInt32 nbytes);
    // 只读发现：hi_interconnect_state → pcie_state → pipe_cfg / svc_map / config_flags
    bool runCE7DiagnosticRead();
    // 经 CE7 向 target 内存写 nbytes 字节
    bool ce7DiagnosticWrite(UInt32 targetAddress, const void *data, UInt32 nbytes);
    // init_config：写 pipe_cfg / svc_map / config_flags / early_alloc / option_flag2
    bool runCE7InitConfig();

    // ===== M0.1c-5 CPU 唤醒与 BMI 传输 =====
    // CORE_CTRL |= 0x2000 唤醒 target CPU
    bool wakeTargetCPUForBMI();
    // BMI 管道结构校验（base/size/dmax/byteswap，不查 IE/watermark）
    bool validateBMIPipeStructure(UInt32 ceId, const Ath10k::CESnapshot &snap) const;
    // 发送一条 BMI 命令并等待响应（CE0 发送 / CE1 接收）
    bool bmiExchange(const void *request, UInt32 requestLength,
                     void *response, UInt32 responseLength);
    // BMI_GET_TARGET_INFO，校验 version/type/length
    bool runBMIGetTargetInfo();

    // ===== M0.1c-6 BMI 内存访问 / PLL / Boot Host Interest =====
    // 只发不等的 BMI 命令（WRITE_MEMORY / LZ_* / DONE）
    bool bmiSendOnly(const void *request, UInt32 requestLength);
    // BMI 读写 target 物理内存（按 256 B 分块）
    bool bmiReadMemory(UInt32 targetAddress, void *outData, UInt32 length);
    bool bmiWriteMemory(UInt32 targetAddress, const void *data, UInt32 length);
    // BMI 读写 SOC 寄存器（PLL 用）
    bool bmiReadSOCRegister(UInt32 address, UInt32 &value);
    bool bmiWriteSOCRegister(UInt32 address, UInt32 value);
    bool bmiWritePLLWord(UInt32 address, UInt32 value);
    // 前置探测：读 Host Interest 若干字并校验
    bool runBMIBoardPrerequisiteProbe();
    // 176 MHz PLL（hw1.1）
    bool configureTargetPLL();
    // Boot Host Interest 五字写入 + 立即回读
    bool writeBootHIWord(UInt32 address, UInt32 value);
    bool verifyBootHIWord(UInt32 address, UInt32 value);
    bool configureBootHostInterest();

    // ===== M0.1c-7 board data 上传 =====
    bool runBMIBoardUpload();

    // ===== M0.1c-8 OTP 下载与执行 =====
    bool bmiLZStreamStart(UInt32 address);
    bool bmiLZData(const UInt8 *data, UInt32 length);
    bool runBMIOtp();

    // ===== M0.1c-9 WLAN 固件下载 =====
    bool bmiFirmwareLZStart(UInt32 address);
    bool bmiFirmwareLZData(const UInt8 *data, UInt32 length);
    bool verifyFirmwareSegments();
    bool runBMIFirmwareDownload();

    // ===== M0.1c-10 Boot HI 收尾 / BMI_DONE / HTC READY =====
    bool finishBootHostInterest();
    bool verifyBootHIOptionsAfterDownload();
    bool prepareHTCReadyReceive();
    bool bmiSendDone();
    bool waitForHTCReady();

    // ===== M1-a HTC 服务建立 =====
    // 在 CE1 当前 dstWriteIndex 挂运行时 RX 描述符（仅首次）
    bool armRuntimeRx();
    // 收到一包后把 CE1 描述符推进到下一槽位
    bool htcRuntimeRepostRx();
    // 保证 CE1 已挂描述符（首次 arm / 后续 repost）
    bool htcEnsureRuntimeRx();
    // 非阻塞消费 CE1 上的包，只处理 HTC trailer 的信用回报
    bool htcRuntimePump(bool &hasPacket);
    // 经 CE0/CE1 提交一条 HTC 控制帧并等待响应
    bool htcSubmitControlFrame(const UInt8 *request, UInt32 requestBytes,
                               UInt16 expectedMessageId,
                               UInt8 *response, UInt32 &responseBytes);
    // 连接 HTT / WMI 服务
    bool runHTCServiceSetup();

    // ===== M1-b1 WMI bootstrap（SERVICE_READY）=====
    // CE2 首次挂 WMI 接收描述符
    bool armWmiRx();
    // 收到事件后把 CE2 描述符推进到下一个槽位
    bool wmiRepostRx();
    // 保证 CE2 已挂描述符（未挂则 arm 或 repost）
    bool wmiEnsureRxArmed();
    bool wmiEnsureRxArmedLocked();
    // M1d119：单所有者泵门（同线程可重入）
    bool wmiPumpEnter();
    void wmiPumpExit();
    bool wmiPumpOnceBody(bool &gotEvent, bool *ce1BudgetExhausted);
    // 只发送不等待的 HTC 控制帧（SETUP_COMPLETE 走这条）
    bool htcSendControlFrame(const UInt8 *frame, UInt32 bytes);
    // 非阻塞推进一次 WMI 管线：CE2 事件 + CE1 信用回报 + 固件心跳
    bool wmiPumpOnce(bool &gotEvent, bool *pumpBusy = nullptr,
                     bool *ce1BudgetExhausted = nullptr);
    // 读并发布 FW_INDICATOR（EVENT_PENDING 表示固件崩溃）
    bool sampleFirmwareIndicator();
    // 把 wmiEvent 合并进 HAL 状态
    void wmiApplyEvent();
    // 发送 SETUP_COMPLETE 并等待 SERVICE_READY(id=1)
    bool runWMIBootstrap();

    // ===== M1-b2 WMI INIT + vdev create =====
    // 初始化 WMI 端点信用账本（用 HTC READY 协商值）
    bool wmiInitCredits();
    // 经 CE3 提交 wmiTxBuffer 里的命令并等 CE3 消费
    bool wmiSubmitCommand(UInt32 bytes, UInt32 &waitedMs);
    // host memory 分配 + WMI INIT + 等 READY(2)
    bool runWMIInit();
    // vdev create（STA 模式）
    bool runWMIVdevCreate();
    // 把固件上报的 target MAC 应用到 net80211
    void applyTargetMac();

    // ===== M1-c2 HTT RX 环 =====
    // VERSION_REQ → RX_RING_CFG → AGGR_CFG，内存：index/ring/pool
    bool runHTTRxSetup();
    // 经 CE4 提交一条 HTT 消息并等 CE4 消费（期间继续收 CE1/CE2 事件）
    bool httSubmitCommand(UInt32 bytes, UInt32 timeoutMs);
    // 等固件的 VERSION_CONF 回复
    bool httWaitVersionReply(UInt32 timeoutMs);

    // ===== M1-c1 扫描命令通路 =====
    // PDEV chain mask（1x1）
    bool runWMIPdevSetup();
    // 把完整信道表交给固件
    bool runWMIScanSetup();
    // START_SCAN + 收集扫描事件与 MGMT_RX
    bool runWMIScan();
    // 提交一条 WMI 命令并等信用归还（顺带收事件）
    bool wmiSubmitAndReclaim(UInt32 bytes, UInt32 reclaimTimeoutMs);
    // 合并一条扫描事件 / 管理帧
    void applyScanInfo();

    // ===== M1-c3 扫描结果接入 net80211 =====
    // ath_newstate 的实体（静态回调里取 if_softc 后转进来）
    int  handleNewState(struct ieee80211com *, enum ieee80211_state, int);
    // 排一次异步扫描（thread_call，绝不在调用方上下文里跑）
    bool queueScanWork();
    // 异步扫描主体：前置命令 → WMI 扫描 → 喂帧 → 发 SCAN_DONE（不做 end_scan）
    void runScanWork();
    static void scanWorkEntry(thread_call_param_t param0, thread_call_param_t param1);
    // 1 Hz 轮询：只有系统真的在请求扫描、且过了退避窗口时才排新一轮。
    // r0 用 end_scan → next_scan 自驱重扫，失败时会毫秒级自旋拖死整机，
    // r1 改成这种"按请求 + 退避"的驱动方式。
    void scanTick();
    static void scanTimerAction(OSObject *owner, IOTimerEventSource *timer);
    // 创建/销毁扫描轮询定时器（挂在主 workloop 上）
    void startScanTimer();
    void stopScanTimer();
    // 把一帧 beacon/probe response 暂存下来（扫描线程里只做拷贝）
    void stageScanFrame(const Ath10k::WMIScanInfo &info);
    // 喂暂存帧（在扫描线程直接调用，与 iwx 的 RX task 上下文一致）
    void feedStagedScanFrames();
    // 一轮扫描的收尾：清节点 → 喂帧 → 发 SCAN_DONE → 更新退避
    void runScanCompletion();
    // 单帧喂入实现（不持 workloop 锁；内部 if_input 会自行取 _fCommandGate）
    bool feedScanFrameTo80211(const UInt8 *frame, UInt32 length, UInt32 channel, UInt32 snr);
    // 选一个合法信道指针（net80211 的 next_scan 依赖 ic_bss->ni_chan）
    struct ieee80211_channel *firstActiveScanChannel();
    // M1-c3 轻量属性（每轮刷新，不碰整组 publishHardwareProperties）
    void publishScan80211Properties();
    void publishScanResultsProperties();
    // 通过 ic_event_handler 告诉 WCL「驱动已就绪」（只发一次）
    void emitDriverReady(bool force = false);

    // ===== M1-d 连接（Association）=====
    // 只在"用户选中某个网络"后（ic_state 进到 AUTH 及以后）才激活，
    // 默认扫描/菜单路径完全不受影响。boot-arg ath10k_join=0 可整体关闭。
    // 认证/关联帧由 net80211 放进 ic->ic_mgtq，驱动用 HTT TX(CE4) 发出。
    void serviceMgmtQueue();
    // M1d3x：TX 队列串行锁。serviceMgmtQueue/serviceDataQueue 会从三个上下文
    // 并发进入（BSD ath_start、CE1 泵 handleHTTMessage、txCall runTxService），
    // 之前只有 txWorkRunning 保护 txCall 自身，两个入口同时看到
    // httTxOwned=false 就会各自 submit → CE4 双提交（ce4-busy/描述符互踩）。
    // 外层 try-lock 拿不到锁就交给 txCall 2ms 后补泵；实际队列逻辑在 *Locked。
    void serviceMgmtQueueLocked();
    // M1-d3：数据面发送（EAPOL / 普通以太网帧走 HTT TX）
    void serviceDataQueue();
    void serviceDataQueueLocked();
    bool submitDataFrame(const UInt8 *frame, UInt32 length, UInt32 retryCount = 0);
    // Caller must hold txQueueLock; IDs are shared by management and data TX.
    UInt16 allocateTxIdLocked();
    // M1-d3：数据面接收（HTT RX 环）
    void serviceHttRxIndication(const UInt8 *f, UInt32 bytes);
    void serviceOneRxMpdu(UInt32 status);
    // M1-d3：固件实际用的是 explicit paddr 模式（HTT 0x12），按地址 id 投递
    void serviceHttRxPaddr(const UInt8 *f, UInt32 bytes);
    bool serviceOneRxPaddr(UInt32 id, UInt32 status, UInt32 msduLength,
                           UInt16 peerId, UInt8 vdevId, UInt8 tid,
                           bool lastInIndication);
    bool recycleRxPaddrBuffer(UInt32 id);
    void dropRxAmsduMembers(const Ath10k::RXAMSDUMember *members, UInt32 count);
    void discardPendingRxAmsduGroup();
    UInt32 deliverRxEthernetAmsduGroup();

    void retryPendingRxPaddr();
    bool publishPendingRxPaddrRefill();
    bool deliverRx80211Frame(const UInt8 *frame, UInt32 length);
    bool deliverRxEthernetFrame(const UInt8 *frame, UInt32 length);
    bool submitMgmtFrame(const UInt8 *frame, UInt32 length);
    bool submitMgmtFrameOnce(const UInt8 *frame, UInt32 length, bool internal = false);
    // CE4 单命令提交（HTT 描述符），有界等待发送完成
    bool ce4Submit(Ath10kDMABuffer &command, UInt32 bytes, const char **reason,
                   bool *uncertain = nullptr);
    // CE1 上的 HTT 消息（0x0e = MGMT_TX_COMPLETION，0x0b = TX_COMPL_IND）
    void handleHTTMessage(const UInt8 *f, UInt32 bytes);
    void handlePeerMapMessage(const UInt8 *f, UInt32 bytes);
    void handlePeerUnmapMessage(const UInt8 *f, UInt32 bytes);
    bool waitForPeerUnmapReply(const UInt8 *mac, UInt8 vdevId, UInt32 timeoutMs);
    // 运行期 RX 泵：连接/关联期间持续收 WMI 事件与 HTT 消息
    void startRxPump();
    void runRxPump();
    void cancelRxPump();
    bool rxPumpIsRunning();
    static void rxPumpEntry(thread_call_param_t param0, thread_call_param_t param1);
    // 连接命令链：VDEV_START → PEER_CREATE → PEER_ASSOC（进 AUTH 时）
    bool runJoinPrepare();
    bool runJoinPrepareLocked();
    bool cleanupPreviousConnection();    // 调用方必须持有 joinLock
    // 连接收尾：PEER_AUTHORIZE → VDEV_UP（进 RUN 时）
    bool runJoinComplete();
    bool runJoinCompleteLocked();   // 调用方必须持有 joinLock
    // M1-d3：vdev start 之后重新下发 RX 环配置并重置投递（固件在 vdev up 前
    // 不会把数据帧写进主机环；bring-up 时那次配置只是占位）
    bool repostHttRxRing();
    // M1-d3：把 net80211 装好的密钥下发给固件（WMI INSTALL_KEY）
    bool installKey(struct ieee80211_node *ni, struct ieee80211_key *k);
    bool installKeyLocked(struct ieee80211_node *ni, struct ieee80211_key *k);
    bool submitConnectCommand(const UInt8 *frame, UInt32 bytes, const char *stage);
    bool buildConnectParams(const char *stage, Ath10k::WmiConnectParams &c);

    // ===== 异步 bring-up =====
    // 固件阶段整体耗时 10s 量级，必须离开 attach() 的同步上下文
    void runBringUp();
    static void bringUpCallEntry(thread_call_param_t param0, thread_call_param_t param1);

    // ===== M0.1c-2 热复位 =====
    bool maskTargetIRQsForWarmReset();
    bool warmResetSI0();
    bool warmResetCPU(const char *stage);
    bool warmResetClearLF();
    bool warmResetCE();
    // 轮询 FW_INDICATOR 直到已初始化；输出耗时与最终值
    bool waitForTargetInit(UInt32 &elapsedMs, UInt32 &indicator);
    bool warmResetTarget();

    // net80211 回调占位（M1~M4 逐步替换）
    static int  ath_newstate(struct ieee80211com *, enum ieee80211_state, int);
    static int  ath_set_key(struct ieee80211com *, struct ieee80211_node *, struct ieee80211_key *);
    static void ath_delete_key(struct ieee80211com *, struct ieee80211_node *, struct ieee80211_key *);
    static void ath_start(struct _ifnet *);
    static void ath_watchdog(struct _ifnet *);

public:
    IOPCIDevice *pciNub;       // AirportItlwm::start() 已使能的 PCI provider
    struct ieee80211com ic;    // 嵌入的 net80211 控制块
    bool attached;             // net80211 是否已完成附着

    // ---- M0.1a 硬件状态 ----
    IOMemoryMap *bar0Map;                  // BAR0 映射
    Ath10kRegisterIO regs;                 // MMIO 访问抽象（带边界/对齐检查）
    UInt32 chipId;                         // SOC_CHIP_ID 原始值
    UInt8  chipRevision;                   // 芯片版本字段
    const Ath10k::HwCandidate *hwCandidate;// 匹配到的硬件候选（可能为 null）
    bool   hardwareProbed;                 // 是否完成探测
    const char *hardwareStatus;            // 探测结果简述（写入属性）

    // ---- M0.1b 唤醒/复位诊断 ----
    UInt16 pciDeviceId;                    // PCI device ID（用于匹配硬件候选）
    UInt8  pcieCapOffset;                  // PCIe capability 偏移
    UInt16 pcieLinkControlBefore;          // 原始 Link Control
    UInt16 pcieLinkControlAfter;           // ASPM 禁用后 Link Control
    bool   aspmDisabled;                   // ASPM 是否成功禁用
    bool   wakeAsserted;                   // 当前是否持有 SOC_WAKE
    UInt32 rtcStateBefore;                 // 唤醒前 RTC_STATE
    UInt32 rtcStateAfter;                  // 唤醒后 RTC_STATE
    UInt32 wakeDelayUs;                    // 唤醒耗时（微秒）
    bool   wakeSucceeded;                  // 唤醒是否成功
    UInt32 wakeRetries;                    // 运行期重新唤醒次数（诊断）
    bool   targetAwake;                    // 最近一次检查时 RTC_STATE 是否 ON
    UInt32 lastRtcState;                   // 最近一次读到的 RTC_STATE 原始值
    bool   lastRtcReadable;                // 该次读取是否成功
    UInt32 globalResetBefore;              // 复位前 SOC_GLOBAL_RESET
    UInt32 globalResetAfter;               // 复位后 SOC_GLOBAL_RESET
    bool   coldResetDone;                  // 是否执行过冷复位
    UInt32 chipIdAttempts;                 // 芯片 ID 读取尝试次数

    // ---- M0.1c CE ring ----
    Ath10kCERing ceSrcRings[Ath10k::kCECount]; // 各 CE 的源 ring
    Ath10kCERing ceDstRings[Ath10k::kCECount]; // 各 CE 的目的 ring
    bool   ringsAllocated;                 // ring 是否全部分配成功
    const char *ringsFailure;              // 分配失败原因
    UInt32 ceConfiguredCount;              // 需要编程的 CE 数量
    UInt32 ceVerifiedCount;                // 最近一次编程后校验通过的 CE 数量
    UInt32 cePipeInitPassCount;            // CE 编程成功次数（热复位要求 >=2）
    bool   cePipesProgrammed;              // CE 管道当前是否处于已编程状态
    bool   cePipesMayBeActive;              // 初始化/清理不确定时，target 仍可能持有 CE DMA 地址

    // ---- M0.1c-2 热复位诊断 ----
    bool   warmResetDone;                  // 热复位是否整体成功
    UInt32 warmResetControlBefore;         // 复位前 SOC_RESET_CONTROL
    UInt32 warmResetControlAfter;          // 复位后 SOC_RESET_CONTROL
    bool   warmSI0Ok;                      // SI0 复位成功
    bool   warmCPU1Ok;                     // 第一遍 CPU 复位成功
    bool   warmCPU2Ok;                     // 第二遍 CPU 复位成功
    bool   warmLFok;                       // LF 定时器清零成功
    bool   warmCEok;                       // CE 复位成功
    UInt32 warmInit1Ms;                    // 第一次 target-init 耗时
    UInt32 warmInit2Ms;                    // 第二次 target-init 耗时
    UInt32 warmIndicator1;                 // 第一次 FW_INDICATOR 终值
    UInt32 warmIndicator2;                 // 第二次 FW_INDICATOR 终值
    UInt32 postWarmChipId;                 // 热复位后芯片 ID（应保持不变）
    bool   chipStableAfterWarm;            // 热复位后芯片版本是否一致

    // ---- M0.1c-3 CE7 诊断通道 ----
    Ath10kDMABuffer ceDiagBounce;          // CE7 传输用的主机 bounce 缓冲
    UInt32 ceDiagCoreCtrl;                 // CORE_CTRL（决定诊断窗口基址）
    UInt32 ceDiagPCIeStateAddress;         // target 的 pcie_state 地址
    UInt32 ceDiagPipeCfgAddress;           // target 的 pipe_cfg 地址
    UInt32 ceDiagServiceMapAddress;        // target 的 svc_to_pipe_map 地址
    UInt32 ceDiagConfigFlags;              // target 的 config_flags 值
    UInt32 ceDiagTransactions;             // 成功完成的 CE7 事务计数
    bool   ceDiagOk;                       // 只读发现是否成功
    bool   ceDiagPoisoned = false;          // CE7 发布描述符后状态不确定时熔断，直到重新初始化设备

    // ---- M0.1c-4 CE7 init_config ----
    UInt32 initConfigOrigFlags;            // 原始 config_flags
    UInt32 initConfigNewFlags;             // 应用后 config_flags
    UInt32 initConfigOrigEarlyAlloc;       // 原始 hi_early_alloc
    UInt32 initConfigNewEarlyAlloc;        // 应用后 hi_early_alloc
    UInt32 initConfigOrigFlag2;            // 原始 hi_option_flag2
    UInt32 initConfigNewFlag2;             // 应用后 hi_option_flag2
    UInt32 initConfigBanks;                // target IRAM bank 数
    bool   initConfigOk;                   // init_config 是否全部成功

    // ---- M0.1c-5 BMI ----
    Ath10kDMABuffer bmiRequestBuffer;      // CE0 发送缓冲（256 B）
    Ath10kDMABuffer bmiResponseBuffer;     // CE1 接收缓冲（256 B）
    bool   cpuWoken;                       // CORE_CTRL |= 0x2000 是否成功
    UInt32 coreCtrlBeforeWake;             // 唤醒前 CORE_CTRL
    UInt32 coreCtrlAfterWake;              // 唤醒后 CORE_CTRL
    bool   bmiTransferUncertain;           // 提交过 DMA 但完成状态未知（禁止重试）
    bool   bmiTimedOut;                    // BMI 是否超时
    bool   bmiOk;                          // GET_TARGET_INFO 是否成功
    UInt32 bmiTargetLength;                // 响应 length 字段
    UInt32 bmiTargetVersion;               // 响应 version 字段
    UInt32 bmiTargetType;                  // 响应 type 字段

    // ---- M0.1c-6 ----
    Ath10k::PLLState pll;                  // PLL 配置状态
    bool   bmiPrereqOk;                    // HI 前置探测是否成功
    UInt32 hiBoardData;                    // hi_board_data
    UInt32 hiBoardDataInit;                // hi_board_data_initialized
    UInt32 hiEarlyAlloc;                   // hi_early_alloc
    UInt32 hiInterconnect;                 // hi_interconnect_state
    UInt32 hiOptionFlag2;                  // hi_option_flag2
    UInt32 hiCalData;                      // hi_cal_data
    bool   pllOk;                          // PLL 是否配置成功
    bool   bootHIOk;                       // Boot HI 是否配置成功
    UInt32 bootHIOptionBefore;             // 写入前 hi_option
    UInt32 bootHIOptionApplied;            // 写入后 hi_option
    UInt32 hiWordsWritten;                 // Boot HI 写入计数

    // ---- M0.1c-7 payload / board ----
    const Ath10kPayload::Profile *payloadProfile; // 选中的 board/firmware payload
    UInt16 pciSubVendorId;                 // PCI subsystem vendor
    UInt16 pciSubDeviceId;                 // PCI subsystem device
    bool   payloadSelected;                // payload 是否匹配到本机板卡
    bool   boardWriteOk;                   // board 写入完成
    bool   boardVerifyOk;                  // board 回读逐字节一致
    UInt32 boardBytes;                     // board data 字节数
    bool   boardUploadOk;                  // board 写入+回读+init 全部通过

    // ---- M0.1c-8 OTP ----
    bool   otpAttempted;                   // 同一次上电内只允许一次
    bool   otpStreamStarted;               // LZ 流已开始
    bool   otpStreamClosed;                // LZ 流已收尾
    bool   otpExecuteAttempted;
    UInt32 otpWireBytesSent;               // 已发送的 wire 字节数
    UInt32 otpLZDataCommands;              // 已发送的 LZ_DATA 命令数
    bool   otpDownloadOk;                  // OTP 数据下载完成
    bool   otpExecuteOk;                   // BMI_EXECUTE 传输/ABI 完成
    UInt32 otpResult;                      // EXECUTE 返回值
    bool   otpResultAccepted;              // 结果被接受（可能忽略非零）
    const char *otpStatus;                 // OTP 阶段状态

    // ---- M0.1c-9 固件 ----
    bool   fwAttempted;
    bool   fwStreamStarted;
    bool   fwStreamClosed;
    UInt32 fwWireBytesSent;
    UInt32 fwLZDataCommands;
    bool   fwDownloadOk;                   // LZ 传输完成
    bool   fwReadbackOk;                   // 6 段回读全部一致
    UInt32 fwReadbackBytes;                // 已校验字节总数
    UInt32 fwVerifiedSegments;             // 已校验段数
    UInt32 fwFailedSegment;                // 失败段号
    UInt32 fwPostVersion;                  // 下载后复读的 target version
    UInt32 fwPostType;
    const char *fwStatus;                  // 固件阶段状态

    // ---- M0.1c-10 ----
    bool   uartDisabled;                   // HI_SERIAL 已清零（关 UART）
    bool   preDoneHIVerified;              // BMI_DONE 前的 HI 终检
    UInt32 bootHIOptionAfterDownload;      // 下载后复读的 hi_option
    bool   bmiClosed;                      // BMI 已永久关闭
    bool   doneAttempted;                  // BMI_DONE 已尝试
    bool   doneSent;                       // BMI_DONE 已被 CE0 消费
    Ath10kDMABuffer htcReadyBuffer;        // CE1 的 2048B HTC 首包缓冲
    bool   htcRxPosted;                    // CE1 RX 描述符已挂
    bool   htcRxOwned;                     // CE1 已让渡给固件
    bool   htcRxCompleted;                 // CE1 收到首包
    bool   htcReadyOk;                     // HTC READY 解析成功
    UInt32 htcRxSlot;
    UInt32 htcRxNext;
    UInt32 htcRxRead;
    UInt32 htcRxWrite;
    UInt32 htcRxBytes;
    UInt32 htcWaitMs;
    UInt32 htcFwIndicator;
    UInt8  htcPrefix[32];
    UInt32 htcPrefixBytes;
    Ath10k::HTCReadyInfo htcReady;         // HTC READY 协商结果
    const char *htcStatus;                 // HTC 阶段状态
    const char *htcParseError;             // HTC READY 解析错误

    // ---- M1-a HTC 服务 ----
    Ath10kDMABuffer htcControlBuffer;      // HTC 控制帧 TX（256 B）
    Ath10kDMABuffer htcCtrlRxBuffer;       // HTC 运行时 RX（2048 B）
    // CE1 包的 CPU 侧副本：解析期间可能因 net80211 回调（密钥安装 → WMI 提交）
    // 重入泵，把同一个 DMA 缓冲 bzero 后重挂。先拷一份再解析，避免外层的
    // 指示/计数读到被清零的内存（paddr 模式下会直接丢帧）。
    UInt8  htcPacketScratch[Ath10k::kHTCReadyBufferBytes];
    UInt32 runtimeRxSlot;                  // 运行时 RX 描述符槽位
    UInt32 runtimeRxNext;                  // 运行时 RX doorbell 值
    bool   runtimeRxArmed;                 // CE1 描述符当前是否已挂
    bool   runtimeRxPoisoned;               // CE1 描述符发布/回收状态不确定，需 target reset
    bool   htcControlTxPoisoned;             // CE0 HTC 控制 TX 发布/消费状态不确定，需 target reset
    UInt32 htcCtrlTxCount;                 // 控制帧发送计数
    UInt32 htcCtrlRxCount;                 // 控制帧接收计数
    UInt32 htcCtrlLastWaitMs;              // 最近一次控制交换耗时
    bool   htcServicesOk;                  // 服务是否全部连接
    const char *htcServiceStatus;          // 服务建立状态
    UInt8  wmiEndpoint;                    // WMI 服务端点
    UInt16 wmiMaxMessageSize;              // WMI 单条消息上限
    UInt8  httEndpoint;                    // HTT 服务端点
    UInt16 httMaxMessageSize;              // HTT 单条消息上限

    // ---- M1-b1 WMI bootstrap ----
    Ath10kDMABuffer wmiRxBuffer;           // CE2 WMI 接收缓冲（2048 B）
    UInt32 wmiRxSlot;                      // WMI 接收描述符槽位
    UInt32 wmiRxNext;                      // WMI 接收 doorbell 值
    bool   wmiRxArmed;                     // CE2 描述符当前是否为已挂状态
    volatile bool wmiRxPoisoned;           // CE2 RX descriptor/host-buffer ownership uncertain
    UInt32 wmiRxBytes;                     // 本次收到的字节数
    UInt32 wmiEventId;                     // 最近一条事件 ID
    UInt32 wmiWaitMs;                      // 等待耗时
    bool   setupCompleteSent;              // SETUP_COMPLETE 已发送
    bool   wmiServiceAvailable;            // 已收到 SERVICE_AVAILABLE(3)
    bool   wmiServiceReady;                // 已收到 SERVICE_READY(1)
    UInt32 wmiServiceBits;                 // SERVICE_AVAILABLE 位图位数
    UInt32 wmiServiceBitmap[4];            // SERVICE_AVAILABLE 位图（最多 128 位）
    UInt32 wmiServiceBitmapFull[32];       // SERVICE_READY 完整服务位图（1024 位）
    bool   wmiServiceBitmapPresent;
    UInt32 wmiFwBuild;                     // 固件 build 号（SERVICE_READY）
    UInt32 wmiAbi[6];                      // firmware ABI 字
    bool   wmiAbiPresent;
    UInt32 wmiRfChains;                    // 固件上报 RF 链数
    UInt32 wmiMemoryRequests;              // host memory 请求数
    UInt32 wmiRegCaps[9];                  // hal_reg_capabilities 前 9 字
    bool   wmiRegCapsPresent;
    UInt8  wmiEvtPrefix[48];               // 事件原始前缀（诊断）
    UInt32 wmiEvtPrefixBytes;
    const char *wmiStatus;                 // WMI bootstrap 阶段状态
    const char *wmiParseError;             // WMI 事件解析错误
    const char *wmiEventStatus;            // WMI 事件等待状态

    // ---- M1-b2 WMI INIT / vdev ----
    Ath10kDMABuffer wmiTxBuffer;           // CE3 WMI 命令缓冲（2048 B）
    Ath10kDMABuffer wmiHostMemory[Ath10k::kWMIHostMemoryMax];
    Ath10k::WMICreditState wmiCredits;     // WMI 端点信用账本
    bool   wmiCreditsReady;
    Ath10k::WMIEventInfo wmiEvent;         // 最近一条事件的解析结果
    Ath10k::WMIEventInfo wmiBoot;          // SERVICE_READY 快照（INIT 的输入）
    bool   wmiInitOk;                      // WMI INIT 完成（READY 且状态为 0）
    bool   wmiReadyEventReceived;          // 收到 READY(2)
    UInt32 wmiReadyStatus;                 // READY 事件里的固件状态字
    UInt32 wmiInitTxBytes;                 // INIT 帧字节数
    UInt32 wmiInitWaitMs;                  // INIT 等待耗时
    UInt32 wmiHostMemoryCount;             // 已分配的 host memory 块数
    UInt32 wmiHostMemoryBytes;             // 已分配字节数
    bool   wmiVdevOk;                      // vdev create 已被 CE3 消费
    bool   wmiVdevTxConsumed;
    UInt32 wmiVdevTxBytes;
    UInt32 wmiVdevWaitMs;
    UInt8  wmiSeq;                         // WMI 端点序号（每条命令递增）
    UInt32 wmiTxSlot;                      // CE3 当前描述符槽位
    UInt32 wmiTxNext;                      // CE3 当前 doorbell 值
    bool   wmiTxOwned;                     // 已提交过命令（不确定时禁止重发）
    bool   wmiTxPoisoned;                  // CE3 descriptor DMA sync ownership uncertain; reset required
    bool   wmiTxConsumed;                  // 最近一条命令已被 CE3 消费
    UInt32 wmiTxSrcWrite;                  // 最近一次 CE3 srcWriteIndex 快照
    UInt32 wmiTxSrcRead;                   // 最近一次 CE3 currentSrcRead 快照
    UInt32 wmiTxSrcWriteRaw;               // CE3 srcWriteIndex 原始寄存器值（自由计数）
    UInt32 wmiTxSrcReadRaw;                // CE3 currentSrcRead 原始寄存器值
    UInt32 ce3Resyncs;
    UInt32 ce3StaleRecoveries;                     // CE3 读写索引重同步次数（诊断）
    const char *wmiTxFail;                 // WMI TX 失败分支（自解释标记）
    UInt32 fwIndicator;                    // FW_INDICATOR 原始值
    UInt32 fwIndicatorBaseline;            // 首次采样值（用于区分陈旧崩溃位）
    bool   firmwareCrash;                  // 固件报告 EVENT_PENDING
    UInt8  targetMac[IEEE80211_ADDR_LEN];  // 固件上报的 MAC
    bool   targetMacValid;
    const char *wmiInitStatus;
    const char *wmiVdevStatus;

    // ---- M1-c2 HTT RX ----
    Ath10kDMABuffer httTxBuffer;           // HTT 命令缓冲（64 B）
    Ath10kDMABuffer httRxIndex;            // 写索引环（8 B）
    Ath10kDMABuffer httRxRing;             // 描述符环（2048 × 4 B）
    Ath10kDMABuffer httRxPool;
    Ath10k::RXBufferOwnership<1023> httRxOwnership;
    Ath10k::RXOrderedQueue<1023> rxPaddrOrdered;
    Ath10k::RXRefillQueue<1023> rxPaddrRefill;
    bool   httSetupOk;
    UInt32 httSetupStage;                  // 0 未开始，1 VERSION_REQ，2 RING_CFG，3 AGGR_CFG
    const char *httSetupStatus;
    bool   httVersionReceived;
    UInt32 httVersionMajor;
    UInt32 httVersionMinor;
    UInt32 httMessages;                    // CE1 上收到的 HTT 消息数
    UInt32 httLastType;
    UInt8  httLastPrefix[16];               // 最近一条 HTT 消息前缀（诊断）
    UInt32 httLastPrefixBytes;
    UInt32 httRxRingPosted;               // 已投递的 RX buffer 数
    UInt8  httSeq;
    UInt32 httTxSlot;
    UInt32 httTxNext;
    bool   httTxConsumed;

    // ---- M1-c1 扫描 ----
    bool   pdevSetupOk;                    // chain mask 已下发
    bool   scanSetupOk;                    // 信道表已下发
    bool   scanOk;                         // 扫描完成且 reason=0
    bool   scanStarted;                    // 收到 SCAN_STARTED
    bool   scanCompleted;                  // 收到 SCAN_COMPLETED
    UInt32 scanEvents;                     // 扫描事件数
    UInt32 scanMgmtFrames;                 // MGMT_RX 帧数
    UInt32 scanReason;                     // 扫描完成原因（0 为成功）
    UInt32 scanLastFreq;                   // 最近一次扫描事件的信道频率
    UInt32 scanWaitMs;                     // 扫描收集耗时
    UInt32 scanBssCount;                   // 去重后的 BSS 数
    const char *pdevSetupStatus;
    const char *scanStatus;
    Ath10k::WMIScanInfo scanInfo;          // 最近一条扫描事件解析结果
    UInt32 scanEvStarted;                  // type=1 STARTED
    UInt32 scanEvCompleted;                // type=2 COMPLETED
    UInt32 scanEvBssChan;                  // type=4 BSS_CHANNEL（固件发现 BSS）
    UInt32 scanEvForeignChan;              // type=8 FOREIGN_CHANNEL
    UInt32 scanEvOther;                    // 其它扫描事件
    UInt32 ce1Frames;                      // CE1 上收到的非 trailer 帧（HTT/控制）
    UInt32 ce1LastEndpoint;
    UInt32 ce1LastBytes;
    struct ScanBssEntry {
        UInt8  mac[6];
        UInt8  ssid[32];
        UInt32 ssidLen;
        UInt32 channel;                    // 信道号（WMI MGMT_RX 给的是信道，不是频率）
        UInt32 snr;
        // M1d58：AP 的 WMM 参数（4×4 字节），连接前下发给固件（0x4006）
        UInt8  wmm[16];
        bool   wmmValid;
        // M1d59：AP 信标里的 RSN IE（关联请求必须与之相容，否则 AP 静默丢弃）
        UInt8  rsn[64];
        UInt32 rsnLen;
    };
    ScanBssEntry scanBss[16];              // 最多记录 16 个 BSS

    // ---- M1-c3 扫描 → net80211 ----
    int (*defaultNewState)(struct ieee80211com *, enum ieee80211_state, int); // net80211 原状态机
    thread_call_t scanCall;                // 异步扫描用 thread call
    IOTimerEventSource *scanTimer;         // 1 Hz 轮询（按请求 + 退避）
    volatile bool scanWorkQueued;          // 已排队但尚未开始
    volatile bool scanWorkRunning;         // 正在执行
    volatile bool scanWorkRerun;           // 执行期间又被请求
    UInt32 scanWorkSeq;                    // 本轮扫描对应的 WCL 请求代次
    volatile bool scanAbortRequested;      // 连接准备要求当前扫描尽快退出
    bool   scanDisabled;                   // boot-arg ath10k_scan=0 或自熔断
    bool   scanSelfFused;                  // 连续失败过多而自行停用扫描
    UInt32 scanTickCount;                  // 定时器 tick 计数（1 Hz）
    bool   scanRequestedPrev;              // WCL 扫描请求上升沿检测
    UInt32 wclScanSeenTick;                // 本次 WCL 扫描请求开始 tick
    bool   wclScanWatchdogDone;            // 本次请求已补发过 SCAN_DONE
    UInt32 scanWatchdogDone;               // 累计补发次数
    UInt32 joinStateSinceTick;             // AUTH/ASSOC/RUN 最近一次进展 tick
    UInt32 joinStateWatchdogResets;        // 卡在 AUTH/ASSOC 被强制回 SCAN 的次数
    UInt32 runKeyWatchdogResets;           // RUN 但 4 次握手未完成，强制重连的次数
    UInt32 ifRunningRepairs;               // IFF_UP 已置但 IFF_RUNNING 缺失的修复次数
    UInt32 scanNextAllowedTick;             // 早于该 tick 不允许开新一轮
    UInt32 scanFailStreak;                 // 连续失败轮数（退避用）
    UInt32 scanRoundStartTick;             // 当前轮开始时的 tick（卡轮看门狗）

    // ---- M1-d 连接 ----
    bool   joinEnabled;                    // false = boot-arg ath10k_join=0
    const char *joinStatus;                // 连接阶段状态串（写入 ioreg）
    UInt32 joinCommands;                   // 已提交的连接命令数
    UInt32 joinCommandFails;               // 连接命令失败数
    UInt32 joinStage;                      // 0=idle 1=start 2=peer 3=assoc 4=auth-wait 5=authorize 6=vdev-up 7=done 8=failed
    UInt32 mgmtTxSubmitted, mgmtTxCompleted, mgmtTxFailed, mgmtTxDropped;
    UInt32 dataTxSubmitted, dataTxCompleted, dataTxFailed, dataTxDropped;
    UInt32 dataTxLastStatus;
    UInt32 dataTxLastLen;
    UInt32 dataTxStatusHist[8];
    UInt32 dataTxEapol;                     // 其中 EAPOL 帧数（四步握手观察点）
    // HTT RX 环软件状态（in-order 语义：bufferIds[readIdx] 消费，回收后 append 到 writeIdx）
    UInt32 httRxReadIdx, httRxWriteIdx;
    UInt16 *httRxIds = nullptr;             // 2048 × u16：槽位 → 缓冲 id
    UInt32 rxIndications, rxMpdus, rxDelivered, rxDropped;
    UInt32 rxIndBad, rxNotDone, rxMode2Drops, rxLastStatus;
    UInt32 rxDecapFormatDrops;
    UInt32 rxRingReposts;                  // RX 环重投递次数（vdev start 后）
    UInt32 rxPaddrInds, rxPaddrMsdus;                            // HTT 0x12 indications / MSDU entries
    UInt32 rxPaddrFragmentInds, rxPaddrFragmentDrops; // unsupported fragment indications / MSDUs
    UInt32 rxPaddrOffloadInds, rxPaddrOffloadDrops; // unsupported offload indications / entries
    UInt32 rxFragIndications, rxFragUnsupportedDrops; // legacy HTT RX_FRAG_IND (0x0a)
    UInt32 rxPaddrOwnershipErrors, rxPaddrNotDone, rxPaddrRecycled;
    UInt32 rxPaddrRawDrops, rxPaddrSnapLlcDrops; // unsupported PADDR decap formats
    UInt32 rxPaddrNonStandaloneDrops; // A-MSDU members not yet reassembled
    UInt32 rxPaddrRecycleFailures, rxPaddrPoolSyncFailures;
    static constexpr UInt32 kRxAmsduMaxMembers = 64;
    Ath10k::RXAMSDUGroup<kRxAmsduMaxMembers> rxAmsduGroup;
    UInt16 rxAmsduPeerId;
    UInt8 rxAmsduVdevId, rxAmsduTid;
    // Set by connection-state callbacks; consumed only by the serialized WMI/RX pump.
    bool rxAmsduResetPending = false;
    UInt32 rxAmsduGroupsStarted, rxAmsduGroupsCompleted;
    UInt32 rxAmsduGroupsDropped, rxAmsduMembersDelivered;
    UInt32 rxPaddrPendingRetries, rxPaddrPendingDrops, rxPaddrPendingHigh;
    UInt32 lastScanRoundEndTick;           // 上一轮扫描结束时的 tick
    UInt32 fastScanCompletions;            // 用现有结果直接完成的请求数（诊断）
    UInt32 scanNodeClears;                  // 历史计数（M1d52 起不再清节点，恒为 0）
    // ---- M1d52：连接取参与认证帧取证 ----
    UInt32 lastVdevStartChannel;            // VDEV_START 实际使用的信道
    UInt32 lastVdevStartPhyMode;            // VDEV_START 的 phy_mode 字段
    UInt32 lastVdevStartFreq;               // VDEV_START 的频率（MHz）
    UInt32 authFrameLen;                    // 最近一次认证请求长度
    UInt8  authFramePrefix[32];             // 认证请求前 32 字节（hex 发布）
    UInt32 authFrameCount;                  // 认证请求发送次数
    // ---- M1d53：对齐参考实现的阶段门禁 ----
    // Ath10kMac 在 Start 阶段必须等 WMI_TLV_VDEV_START_RESP_EVENTID(0x5001)，
    // 在 Peer 阶段必须等 HTT type 3（peer map），否则不发认证帧。
    // 真机 M1d52：认证帧完美、信道正确、TX 完成正常，但 AP 零响应 —— 正是缺这两步等待。
    bool   vdevStartReplied;                // 已收到 0x5001
    UInt32 vdevStartStatus;                 // 0x5001 里的 status（0 = 成功）
    UInt32 vdevStartReplyEvents;             // 0x5001 事件计数（任意泵线程记账）
    bool   vdevStopIssued;                   // VDEV_STOP 已提交，等待 stopped event
    bool   vdevStopReplied;                  // 已收到 WMI_TLV_VDEV_STOPPED_EVENTID
    UInt32 vdevStopReplyEvents;              // 0x5002 事件计数
    bool   peerMapped;                      // 已收到 HTT type 3
    UInt16 peerId;                          // 固件分配的 peer id
    UInt32 httPeerMapCount;                 // 收到 HTT peer map 的次数
    Ath10k::PeerMapTracker<Ath10k::kPeerMapMaxIds> peerMapTracker;
    bool   peerDeleteAwaitingUnmap;
    UInt8  peerDeleteMac[6];
    UInt8  peerDeleteVdevId;
    UInt32 httPeerMapRejected, httPeerUnmapCount, httPeerUnmapUnknown;
    UInt32 peerUnmapWaits, peerUnmapTimeouts;
    // M1d56：连接前必须让固件停下正在进行的扫描（参考实现 buildWMIStopScan）。
    // 扫描期间固件在别信道上，认证/关联帧会被丢弃或超时。
    UInt32 scanStopSends;
    UInt32 scanStopOk;
    UInt32 scanStopWaits;
    UInt32 scanStopTimeouts;
    bool   stopFirmwareScan(const char *stage);
    // M1d67：WMI ECHO 屏障 + HTT 建立顺序修正
    bool   runWMIEchoBarrier();             // 发送 0x1d001 并等回复
    bool   runConnectionBarrier();          // VDEV_UP 后的 Barrier（cookie 0xa7100047）
    bool   echoBarrierOk;                   // 屏障是否得到回复
    const char *wmiEchoStatus;              // echo 屏障结果
    UInt8  wmiEchoSeq;                      // echo 实际使用的 HTC 序列号
    // M1d79：echo 回复必须是**常驻状态**。
    //
    // 参考实现 Ath10kWMI.hpp:752 在解析器里直接置 `echo->replyReceived=true`，
    // 再由 Ath10kPCIDevice.cpp:2045-2062 的状态机统一判定是否完成 ——
    // 也就是说"谁在等待"不影响回复的记账。
    // 我们原来只在"等回复"的循环里比对下一条事件：真机 M1d76/M1d77/M1d78
    // 的 echo-reply-timeout 就是假阴性 —— 回复与信用回报同帧，
    // wmiSubmitAndReclaim 的回收循环先消费掉这帧（信用入账）并丢弃事件 id，
    // 之后的 5 s 等待循环永远看不到它。
    UInt32 wmiEchoReplies;                  // 解析到的 0x1d001 事件总数（取证）
    bool   wmiEchoReplySeen;                // 本次 echo 提交后是否见过回复
    UInt32 wmiEchoReplyEarly;               // 回复在提交/回收窗口内到达的次数
    UInt32 wmiEchoReplyLate;                // 回复在等待窗口内到达的次数
    // M1d57：CE4 描述符是否已被设备消费（参考实现用 currentSrcRead==txNext 判定）。
    // 未消费就重发会覆盖设备尚未读取的描述符 —— 真机 M1d55 的"4 次提交全失败"
    // 就是这条：超时回收后立刻重发，把同一 slot 又写了一遍。
    bool   ce4DescriptorConsumed();
    bool   mgmtRetryPending;                // 待重发（延迟 250 ms，对齐参考实现）
    UInt64 mgmtRetryDueAbs;                 // 重发到期时间
    UInt8  peerVdevId;                      // peer map 里的 vdev id
    UInt8  peerMapMac[6];                   // 最近一次 peer map 的 BSSID
    bool   peerMapMacValid;                 // peerMapMac 是否有效
    UInt32 peerReused;                      // 复用已映射 peer 的次数
    // 多 BSSID peer 缓存：切换 AP 后不能丢掉旧映射，否则固件不会重发 map。
    UInt8  peerCacheMac[4][6];
    UInt16 peerCacheId[4];
    UInt8  peerCacheVdev[4];
    UInt32 peerCacheUsed;
    bool vdevStartIssued;                   // VDEV_START 已提交（可能未回复）
    bool vdevStarted;                       // 当前 vdev 已 START
    bool vdevDownDone;                      // VDEV_DOWN 已提交；重试时不得重复下发
    bool peerCreateIssued;                  // PEER_CREATE 已提交（可能未映射）
    bool peerCreated;                       // 当前 peer 已创建
    bool cleanupPending;                    // 回退 SCAN 后待异步清理 peer/vdev
    UInt16 dot11TxSeq;                      // 802.11 数据帧序列号
    UInt32 lastWclScanSeq;                  // 已见过的 WCL 扫描请求代次
    bool   joinPeerAssocPrepare;            // boot-arg ath10k_peerassoc_prepare（默认 0）
    bool   joinAssocVariants;               // boot-arg ath10k_assoc_variants（默认 0，M1d85 实验）
    bool   joinPeerAssocAuthorize;          // boot-arg ath10k_peerassoc_authorize（默认 1）
    bool   rxRecycleEnabled;                // boot-arg ath10k_rx_recycle（默认 0，M1d90 实验）
    UInt32 joinTxPowerHalfDbm;              // boot-arg ath10k_txpower（默认 30 = 15 dBm）
    bool   joinConnectionBarrier;           // boot-arg ath10k_conn_barrier（默认 0；我们的固件不回复 0xa7100047）
    bool   connectionBarrierOk;
    const char *connectionBarrierStatus;
    UInt32 connectionBarrierReplies;
    bool   assocRetryEnabled;               // boot-arg ath10k_assoc_retry（默认 1）
    bool   assocRespSeen;                   // 本次连接是否收到关联响应
    volatile bool assocRetryWanted;         // scanTick 只置位，真正发送在 txCall
    UInt8  wmiEventRaw[64];                 // 最近一条 WMI 事件原文（解析 0x5001 用）
    UInt32 wmiEventRawBytes;
    bool   waitForVdevStartReply(UInt32 timeoutMs);
    bool   waitForVdevStopReply(UInt32 timeoutMs);
    bool   waitForPeerMapReply(UInt32 timeoutMs);
    bool   pumpCE1PeerMapRaw(bool &gotPacket);
    UInt32 keyInstalled, keyPairInstalled, keyGroupInstalled, keyFails;
    UInt32 keyCalls;
    UInt32 keyLastCipher, keyLastGroup, keyLastLen, keyLastIndex;
    UInt32 keyCreditRetries;
    // ---- M1d43：四步握手与数据面专项 ----
    // 参考实现（Ath10kMac）在同板卡上验证过的两条语义：
    //   1. 安全网络在**装好密钥之前**不能把 peer 置为已授权（PEER_AUTHORIZE 值必须是 0），
    //      否则固件会按"已加密端口"过滤，明文的 EAPOL #3 可能直接被丢；
    //   2. 端口授权前数据帧走非 QoS（TID 16），授权后才允许加密标志 0x42。
    bool   portAuthorized;                  // PEER_AUTHORIZE(1) 是否已下发成功
    UInt32 peerAuthorizeSends;              // PEER_AUTHORIZE 提交次数（含 0 值）
    UInt32 peerAuthorizeFails;
    UInt32 rxDataFrames;                    // 进入 deliverRx80211Frame 的数据帧
    UInt32 rxMode2Delivered;                // 固件已转 802.3 并成功投递
    UInt32 rxEapolSeen;                     // HTT 指示里识别到的 EAPOL（含 mode2）
    UInt32 rxEapolDelivered;                // 成功交给 net80211 的 EAPOL
    UInt32 eapolRxMsg1, eapolRxMsg3, eapolRxOther;
    UInt32 eapolRxLastInfo;
    UInt32 eapolRxLastSuppState;
    UInt32 eapolRxLastRsnState;
    UInt32 eapolRxLastNiFlags;
    UInt32 eapolRxLastNodeIsBss;
    UInt32 eapolRxLastIeeeState;
    // M1d132：判断 EAPOL 是否进入 net80211 的四步握手状态机。
    // 参考 ieee80211_input.c:1126-1142：只有 RSNON 置位时 EAPOL 才会走
    // ieee80211_eapol_key_input；RSNON=0 时会被当作普通数据帧交给上层。
    UInt32 eapolRxLastFlags;                // EAPOL 到达时的 ic_flags
    UInt32 eapolRxLastProtos;               // ni_rsnprotos（RSN/WPA/NONE）
    UInt32 eapolRxLastReplayOk;             // ni_replaycnt_ok
    UInt32 eapolRxLastReplayCnt;            // ni_replaycnt 低 32 位
    UInt32 rsnSuppRepairs;
    UInt32 niPmkRepairs;
    UInt32 eapolInlineRsnRepairs;
    UInt32 rsnNewPtkRepairs;
    UInt32 eapolTxMsg2, eapolTxLastInfo;
    UInt32 eapolTxFrameLen;                 // 仅保存长度，不保存 EAPOL 帧内容
    static constexpr UInt32 kEapolHist = 4;
    UInt32 eapolAnonceCount;            // 仅计数，不保存 ANonce
    UInt32 eapolTxFrameLenHist[kEapolHist];
    UInt32 eapolTxFrameCount;
    UInt32 eapolMsg1FrameLenHist[kEapolHist];
    UInt32 eapolMsg1FrameCount;
    UInt32 rxMode2Eapol;                    // 以"已转以太网"形式到达的 EAPOL（会被丢）
    UInt32 rxProtected;                     // 带 Protected 位的数据帧
    UInt32 rxProtectedDrops;                 // 带 Protected 位但尚无密钥而丢弃
    UInt32 rxHwdec;                         // 固件已解密但 Protected 位被清零的数据帧
    UInt32 rxBsdInput;                      // ieee80211_input 后 BSD if_ipackets 增加的数据帧
    UInt32 rxNullFrames;                    // 数据帧里的 NODATA（null/QoS-Null）帧
    // M1d125：最近 4 个非管理数据帧的长度，不保存原始 RX 内容。
    static constexpr UInt32 kRxSniffSlots = 4;
    UInt32 rxSniffLen[kRxSniffSlots];
    UInt32 rxSniffCount;
    // M1d123：HTT SEC_IND（type 0x0b）——固件对 SET_KEY 的实际确认。
    // 参考实现判据：pair CCMP=0x86，group TKIP=4，group CCMP=6。
    UInt32 secIndCount;
    UInt32 secIndPairCcmp;
    UInt32 secIndGroupTkip;
    UInt32 secIndGroupCcmp;
    UInt32 secIndOther;
    UInt32 secIndLastFlags;
    UInt32 secIndLastPeer;
    UInt32 rxQosStripped;                   // 固件保留 QoS 位却剥离 QoS Control 的修正次数
    UInt32 rxDecapFixups;                   // 固件解密帧交付格式归一化次数（IV 残留剥离 / Protected 位清零）
    UInt32 rxDeferredOk;                    // 因重入而延后投递、随后成功喂入的帧
    UInt32 rxDeferredOverflow;              // 延后队列溢出
    UInt32 dataTxSecured;                   // 以加密标志（0x42）提交的数据帧
    UInt8  dataTxLastTid;                   // 最近一帧数据的 TID（诊断）
    UInt8  dataTxLastFlags;                 // 最近一帧数据的 HTT flags（诊断）
    // ---- M1d44：命令顺序开关 + 固件断言诊断 ----
    // 真机 M1d43 判读：连接链 6 条命令全部成功、mgmt-tx 2/2、assoc-resp 已收到，
    // 但最后一条 PEER_AUTHORIZE 提交后固件断言（FW_INDICATOR.EVENT_PENDING 常驻），
    // 之后每次泵都失败 → RX 泵退出 → EAPOL 永远不来。
    // 参考实现的阶段顺序是 PeerAssoc → **Authorize** → Up，本项目 M1d31 曾反过来。
    bool   joinAuthorizeBeforeUp;           // boot-arg ath10k_auth_before_up（默认 1）
    bool   joinRxCfgOnUp;                   // 兼容诊断字段；ath10k_rxcfg_on_up 已被强制禁用
    bool   joinPeerAssocRefresh;            // boot-arg ath10k_peerassoc_refresh（默认 1）
    UInt32 fwCrashValue;                    // 触发崩溃判定的 FW_INDICATOR 原值
    UInt32 fwPendingSamples;                // EVENT_PENDING 连续采样次数
    UInt32 fwCrashCount;                    // 累计判定次数
    const char *rxPumpLastError;            // RX 泵最后一次退出的原因串
    UInt32 vdevUpAid;                       // VDEV_UP 实际使用的 AID
    // ---- M1d45：连接触发状态机自愈 ----
    // 真机复现：一次触发后 runJoinPrepare 没成功（joinStage 仍为 0），
    // 而复位条件写成 `joinTriggered && joinStage > 0`，于是 joinTriggered
    // 永久为 true：之后所有点击都是 kick-ignored-already，连扫描都被挡住。
    UInt32 joinTriggerTick;                 // 最近一次置位 pending/triggered 的 tick
    UInt32 joinStuckResets;                 // 因"卡在已触发"而强制复位的次数
    UInt32 joinWatchdogResets;              // 看门狗复位次数
    // ---- M1d46：连接命令序列互斥 + 逐命令诊断 ----
    // runJoinPrepare 跑在扫描 worker 线程，runJoinComplete / installKey 跑在
    // RX 泵线程，两者共用 wmiTxBuffer 与 CE3，之前完全没有互斥：
    // 真机出现过 join-commands=3 但 join-stage=2（一条命令在途时另一线程改了
    // 状态），也足以让 WMI 帧交错、固件断言。这里用 IOLock 串行化。
    IOLock *joinLock;
    UInt32 joinLockWaits;                   // 需要等待锁的次数
    // 持锁期间会把 CE1 泵空，可能把数据帧喂进 net80211 并再次触发 set_key。
    // 为了不自锁（IOLock 不可重入），持锁期间数据帧一律走延后队列。
    volatile bool joinSequenceActive;
    UInt32 joinLockFails;                   // 取锁失败（超时）次数
    static constexpr UInt32 kJoinCmdSlots = 5;   // VDEV_START/PEER_CREATE/PEER_ASSOC/VDEV_UP/PEER_AUTHORIZE
    UInt32 joinCmdAttempts[kJoinCmdSlots];
    UInt32 joinCmdFails[kJoinCmdSlots];
    const char *joinLastCmd;                // 最近一条命令名
    bool   joinLastCmdOk;                   // 最近一条命令结果
    UInt32 joinEndScanCalls;                // 调用 ieee80211_end_scan 的次数
    UInt32 joinPostEndScanState;            // end_scan 返回后的 ic_state（仍为 SCAN = 没选到 BSS）
    // join-status 会被后续事件覆盖，保留最近 8 次变化（1 Hz 采样）
    static constexpr UInt32 kJoinHistSlots = 8;
    char   joinHist[kJoinHistSlots][56];
    UInt32 joinHistCount;
    // ---- M1d47：状态机异步化（对齐 itlwm 的 iwx/iwm 模型）----
    // itlwm 的 ic_newstate 只记录目标状态并 task_add 到专用队列，重活由
    // newstate_task 完成后再调 sc_newstate。我们原来在 ic_newstate 里同步跑
    // 3~6 条 WMI 命令（最长十几秒），而且 RUN 是在 RX 泵线程喂关联响应时被
    // 调进来的——整条 RX 线程因此被占住，EAPOL 自然收不到。
    // 队列语义（有界/丢最旧）由 Ath10k::NewStateQueue 实现，
    // 它能在 tests/ath10k-policy-selftest.cpp 里离线验证。
    Ath10k::NewStateQueue pendingStates;
    IOSimpleLock *stateQueueLock;
    thread_call_t joinWorkCall;
    bool joinWorkRunning;             // protected by stateQueueLock
    bool joinWorkRerunPending;        // coalesces producers while the worker is active
    UInt32 joinWorkRuns;                    // worker 执行次数（诊断）
    UInt32 joinCompleteSkips;               // stage 7 后重复 RUN 的幂等跳过次数
    UInt32 joinStateDrops;                  // 队列满丢弃的旧状态数
    void   enqueueNewState(enum ieee80211_state nstate, int arg);
    void   runJoinWork();
    static void joinWorkEntry(thread_call_param_t p0, thread_call_param_t p1);
    bool   joinLockAcquire(const char *who);
    void   joinLockRelease();
    void   markConnectionCleanupPending();
    bool   takeConnectionCleanupPending();
    void   retryDeferredConnectionCleanupAfterCredit();
    void   scheduleJoinWork();
    void   cancelJoinWork();
    void   noteJoinStatus();
    // 重入保护：net80211 处理 EAPOL #3 时会回调 ath_set_key → WMI 提交 → 泵 CE1，
    // 该泵可能再次给出数据帧。若直接递归 ieee80211_input，会打断正在进行的
    // 四步握手状态机，所以先复制到延后队列，等外层 input 返回后再喂。
    bool   in80211Input;
    static constexpr UInt32 kRxDeferMax   = 8;
    static constexpr UInt32 kRxDeferBytes = 2048;
    struct RxDeferSlot {
        UInt32 length;
        UInt8  data[kRxDeferBytes];
    };
    RxDeferSlot rxDefer[kRxDeferMax];
    // 正在投递的那一帧先拷到这里：投递过程中若又重入并写满环形队列，
    // 可能会回卷覆盖正在读的槽位。
    UInt8  rxDeferScratch[kRxDeferBytes];
    UInt32 rxDeferHead, rxDeferTail, rxDeferCount;
    bool   submitPeerAuthorize(bool authorized);
    bool   deliverRx80211FrameNow(const UInt8 *frame, UInt32 length);
    bool   deferRx80211Frame(const UInt8 *frame, UInt32 length);
    void   drainDeferredRxFrames();
    UInt32 wmiReclaimTimeouts;             // credit 回收超时次数（命令已发但信用未回）
    UInt32 wmiReclaimPumpFails;            // 回收阶段泵失败次数（命令已提交，不判失败）
    UInt32 rxRepostResyncs, rxRepostFailures;   // CE1 补缓冲：重挂载 / 真失败
    // 连接重试控制：每次 WCL 请求最多尝试 kJoinMaxAttemptsPerRequest 次，
    // 两次尝试之间至少间隔 kJoinRetryCooldownTicks 个 tick（防 SCAN↔AUTH 死循环）
    UInt32 joinRequestSeq;                 // WCL 请求代次（0→1 跳变即"新的一次点击"）
    UInt32 joinTriggersForSeq;             // 本代次已触发次数
    UInt32 joinAbortResets;                // 因回退到 SCAN 而复位的次数
    bool   joinRequestedPrev;
    UInt32 mgmtTxRetries, mgmtTxRetrySuccess;   // 管理帧重发次数 / 重发成功次数
    UInt32 dataTxUnconfirmed;               // 数据帧已发出但未收到完成事件
    UInt32 dataTxAsyncCompletions;          // 数据完成事件后异步服务次数
    UInt32 joinPeerAssocAttempts, joinPeerAssocFails;
    // 关联请求帧的 IE 诊断（判断 AP 为什么不回应关联）
    UInt32 mgmtAssocSeen, mgmtLastIeLen;
    char   mgmtLastIeTags[160];
    UInt32 scanDirected, scanChannelCountUsed;   // 本轮扫描是否定向 / 实际信道数
    // 连接命令失败的持久记录（不被后续 kick 状态覆盖）
    const char *joinLastFailStage;         // 失败的命令名
    const char *joinLastFailReason;        // 失败原因（wmiTxFail 等）
    UInt32 joinAuthorizeAttempts, joinAuthorizeFails;
    UInt32 joinVdevUpAttempts, joinVdevUpFails;
    UInt32 mgmtRxTotal;                    // MGMT_RX 总帧数
    UInt32 mgmtRxAuth, mgmtRxAssocResp, mgmtRxDeauth, mgmtRxOther;
    UInt32 mgmtRxDeauthReason;              // M1d92：deauth reason code
    UInt8  mgmtRxDeauthSource[6];
    UInt8  mgmtRxDeauthBssid[6];
    UInt8  mgmtRxLastSubtype, mgmtRxLastState;
    // 最近 16 帧 MGMT_RX 的 subtype（环形），用来看关联响应到底以什么类型出现
    UInt8  mgmtRxHist[16] = {};
    UInt32 mgmtRxHistPos;
    // M1d81：MGMT_RX 事件的 (subtype, channel, status) 环形轨迹。
    // 用来回答两个问题：关联响应（0x10）到底出现过没有；如果出现过，
    // 固件给的 status 是不是非 0（本项目原来只收 status==0 的帧）。
    struct MgmtRxTrace { UInt8 subtype; UInt8 channel; UInt32 status; };
    MgmtRxTrace mgmtRxTrace[8] = {};
    UInt32 mgmtRxTracePos;
    UInt32 mgmtRxStatusZero, mgmtRxStatusNonZero, mgmtRxLastStatus;
    // M1d89：关联响应固定字段（cap/status/aid），用于确认 AP 是否真的接受关联。
    UInt32 assocRespCap, assocRespStatus, assocRespAid;
    UInt32 joinEnteredRun;                  // net80211 真正进入 RUN 的次数
    // M1d89：目标 BSS 的 RSN IE 解析结果（只做诊断；写回仍由 applyApRsnCiphers）
    UInt32 targetRsnLen, targetRsnGroup, targetRsnPairwise, targetRsnCaps;
    UInt32 joinFeedOk, joinFeedSkipped;    // 连接期间喂给 net80211 的管理帧
    // ---- M1d48：TX 异步化（对齐 itlwm 的 if_start 模型）----
    // iwm/iwx 的 if_start 只提交、不等完成；完成事件异步处理，卡住由 watchdog 兜底。
    // 我们原来在 if_start 里同步等 HTT 完成（管理帧 3×300 ms、数据帧 20 ms），
    // 会把调用线程（常常就是 RX 泵线程）占住。
    UInt8  httTxKind;                       // 0 = 数据，1 = 管理
    UInt64 httTxStartAbs;                   // 提交时刻（mach_absolute_time）
    UInt32 mgmtRetryCount;                  // 本次管理帧已重发次数
    UInt32 mgmtRetryLength;                 // 待重发帧长度
    UInt8  mgmtRetryBuffer[2048];           // 与 kMgmtTxBufferBytes 一致（单帧上限）
    UInt32 mgmtTxAsyncRetries;              // 完成事件报错后的重发次数
    UInt32 mgmtTxTimeouts;                  // 完成事件超时次数
    UInt32 txCe4Stalls;                     // 超时但 CE4 描述符仍未被消费的次数
    bool   txCe4StallLogged;                 // 同一在途 DMA 卡死只记录一次
    // M1d68：忙时"让一让"的计数（不是丢弃），并立刻安排补泵
    // M1d70：HTT RX 上的管理帧计数（关联响应/deauth 走这条路）
    // ---- M1d71：HTC 信用取证（一次开机判定四个假设）----
    UInt32 wmiPumpCalls;            // 泵被调用次数
    // M1d119：CE2/wmiRxBuffer 只允许一个线程同时访问。
    IOSimpleLock *wmiPumpStateLock;
    Ath10k::PumpGate wmiPumpGate;
    UInt32 wmiPumpBusySkips;        // 其他线程已持有泵门的次数
    UInt32 wmiFramesRead;           // 从 CE2 读到的帧数
    UInt32 wmiCreditRecords;        // trailer 里属于本端点的信用记录条数
    UInt32 wmiCreditForeign;        // 端点不匹配的记录条数
    UInt32 wmiCreditMalformed;      // 非法记录条数
    UInt32 wmiCreditApplied;        // WMI(CE2) 路径实际入账的帧数
    UInt32 ce1CreditApplied;        // HTT(CE1) 路径实际入账的帧数
    UInt32 ce1CreditRecords;        // CE1 trailer 里属于本端点的记录条数
    UInt32 wmiCreditRejects;        // 入账被拒（giveBack 失败）次数
    UInt32 wmiLastCost;             // 最近一次 reserve 的信用成本
    UInt32 wmiLastFrameBytes;       // 对应帧长
    UInt32 wmiLastAvailable;        // reserve 后的可用量
    UInt32 wmiLastOutstanding;      // reserve 后的在途量
    const char *wmiParseLastError;  // 最近一次解析错误原文
    UInt32 rxMgmtFrames;
    UInt32 rxMgmtDelivered;
    UInt32 mgmtTxDeferred;
    UInt32 dataTxDeferred;
    // M1d122：EAPOL 优先发送。if_snd 是单 FIFO，msg2 可能排在 mDNS/IPv6
    // 后面；AP 等不到 msg2 会重发 msg1 并更换 ANonce，导致 msg3 对不上。
    // 这里最多旁路 8 个普通帧，先发 EAPOL，再按原顺序补发旁路帧。
    static constexpr UInt32 kDataSkipMax = 16;
    static constexpr UInt32 kDataTxMaxSubmitRetries = 2;
    UInt32 dataSkipLength[kDataSkipMax];
    UInt8  dataSkipRetries[kDataSkipMax];
    UInt8  dataSkipData[kDataSkipMax][2048];
    UInt32 dataSkipHead;
    UInt32 dataSkipTail;
    UInt32 dataSkipCount;
    UInt32 dataSkipDrops;
    UInt32 eapolPrioritySends;
    UInt32 dataTxHeldForHandshake;
    void   scheduleTxService(UInt32 delayMs = 2);
    void   cancelTxService();
    UInt32 wmmSends;                        // 已下发的 WMM 参数命令数
    // M1d59：关联请求里的 RSN IE（用于和 AP 的对比）
    UInt8  assocRsn[64];
    UInt32 assocRsnLen;
    UInt32 assocFrames;
    UInt8  apHtCaps[40];                    // AP 的 HT Capabilities IE（tag 45）
    UInt32 apHtCapsLen;
    UInt8  assocHtCaps[40];                 // 关联请求里的 HT Capabilities IE
    UInt32 assocHtCapsLen;
    UInt8  assocHead[64];                   // 关联请求前 64 字节（帧头取证）
    UInt32 assocHeadLen;
    UInt32 mgmtTxCompletedAuth;             // 完成事件属于认证帧
    UInt32 mgmtTxCompletedAssoc;            // 完成事件属于关联帧
    UInt32 mgmtTxLastSubtype;               // 最近一次提交的管理帧子类型
    // M1d62：管理帧完成状态直方图（0..4）。
    // ath10k 的 htt_mgmt_tx_status 很可能是 OK=1/FAILURE=2/DROP=3，
    // 而我们按"0=成功"判定——先用数据把真实分布弄清楚，不再猜。
    UInt32 mgmtTxStatusHist[5];
    // M1d65：联调用的自测连接。把胶水层 setSSID/setWPA 的动作（
    // AirportItlwm.cpp:192-198）搬到驱动里，这样不需要用户在 UI 里点选
    // 也能跑完整条认证/关联链路，便于自动化验证。
    // 仅用于调试；正式发布前把 kAutoJoinEnabled 置 false。
    bool   autoJoinApplied;                 // 已下发目标 SSID + RSN 参数
    void   applyAutoJoin();                 // 见 .cpp
    UInt8  autoJoinPmk[32];                 // 连接流程使用，禁止作为诊断输出
    bool   autoJoinPmkValid;
    bool   forceAutoJoinPsk;                // boot-arg ath10k_force_psk（默认 1）
    UInt32 autoJoinPskReasserts;            // ic_psk 被覆盖后恢复的次数
    UInt32 assocPrivacyFixups;              // 补上 Privacy 位的关联请求数
    UInt32 mgmtTxLastLen;                   // 最近一次管理帧的帧长
    UInt32 mgmtTxLastDescBytes;             // 对应的 HTT 描述符长度（含内联部分）
    // M1d60：按 AP 的实际 RSN IE 校正本端的组播/单播套件。
    // 真机 M1d59 证据：AP 组密钥 CCMP、支持 {CCMP,TKIP}，
    // 我们的关联请求却只要 TKIP（ic_rsnciphers 被 WCL 配成 TKIP），
    // AP 于是静默丢弃关联请求。这里在认证之后、关联之前改正。
    UInt32 rsnFixups;                       // 校正次数
    UInt8  rsnChosenGroup;                  // 实际使用的组播套件（0=未改）
    // M1d83：AP 的 PMF（802.11w）要求
    bool   pmfRequested;                    // 已为当前 AP 置上 F_MFPR
    UInt32 pmfApCaps;                       // AP RSN IE 的 RSN Capabilities
    UInt32 pmfFixups;                       // 依据 AP 设置 PMF 的次数
    UInt32 authPadApplied;                  // M1d84 临时诊断：认证帧被撑大的次数
    // M1d85（实验）：关联请求 IE 变体重发，用来找出"让 AP 不回"的那个 IE。
    UInt32 assocTxCount;                    // 关联帧提交次数（决定变体）
    UInt32 assocVariantSent;                // 最近一次提交用的变体 0=原样 1=去HT 2=去HT+WMM
    UInt32 assocRespCount;                  // 收到的关联响应数
    UInt32 assocVariantResp;                // 收到关联响应时对应的变体
    UInt32 assocLastTxTick;                 // 最近一次提交的 1Hz tick
    UInt8  assocOriginalBuffer[512];        // 未经变体裁剪的原始关联帧（供重发）
    UInt32 assocOriginalLength;
    // M1d87（测试）：从 boot-arg `ath10k_autojoin_psk` 读真实口令，
    // 用 PBKDF2-SHA1 推导 PMK，让自测连接能走完四步握手。
    // 口令只存在内核内存与 NVRAM boot-args 里，不写进源码/文档。
    char   autoJoinPsk[64];
    UInt32 autoJoinPskLen;
    UInt32 autoJoinPskDerived;
    bool   applyApRsnCiphers();
    bool   wmmFromAp;                       // WMM 参数来自 AP 的 IE（否则为默认值）
    UInt8  negotiatedWmm[16];               // 本次连接下发的 WMM AC 参数
    bool   negotiatedWmmValid;
    UInt32 peerStateEvents;                 // 收到的 PEER_STATE 事件数
    UInt32 peerStateFlags;                  // 最近一次 PEER_STATE 的 flags
    bool   peerAssocCreditOk;               // PEER_ASSOC 的信用已归还（固件确认消费）
    UInt32 mgmtRetryDeferred;               // 延迟重发次数
    UInt32 mgmtTxLastStatus;                // 最近一次完成事件的状态
    const char *mgmtTxFailReason;           // none / timeout / completion-status / retry-submit
    UInt32 txWatchdogRecoveries;            // 在途超时被 watchdog 清理的次数
    bool   txWatchdogBusy;                  // 避免 watchdog 内部递归
    // M1d50：TX 超时恢复放到独立 thread_call（对齐 itlwm：watchdog 里不做重活）
    thread_call_t txCall;
    bool txWorkRunning;                 // protected by stateQueueLock
    bool txWorkRerunPending;             // coalesces concurrent worker entries
    UInt32 txServiceRuns;
    // TX 队列串行锁（可睡眠 IOLock）：串行化三个并发入口对 httTxOwned/CE4
    // 唯一在途槽的争用。ce4Submit 内部有 IOSleep 等待，不能用自旋锁。
    // 只用 try-lock，绝不阻塞持锁者以外的线程。
    IOLock *txQueueLock;
    bool connectionCleanupActive;       // serializes the cleanup operation itself
    bool connectionCleanupBlocked;      // keeps runtime HTT TX stopped after partial teardown
    UInt32 txQueueLockSkips;                 // try-lock 失败转 txCall 补泵的次数
    UInt32 httTxCompletionSeen;             // 收到的 0x0e/0x07 完成事件总数
    UInt32 httTxCompletionMismatch;         // 完成事件与在途 id 不匹配的次数
    static void txServiceEntry(thread_call_param_t p0, thread_call_param_t p1);
    void runTxService();
    // 把 HAL 的在途状态打包给策略层（匹配/超时/重发判定都在 Ath10kPolicy.hpp）
    Ath10k::TxSlot txSlot() const
    {
        Ath10k::TxSlot s;
        s.owned = httTxOwned;
        s.id = httTxIdCurrent;
        s.kind = httTxKind;
        s.retries = mgmtRetryCount;
        return s;
    }
    void   serviceTxWatchdog();
    UInt16 httTxId;                        // 轮转的 TX descriptor id
    UInt16 httTxIdCurrent;                 // 在途 TX id
    bool   httTxOwned, httTxComplete;
    UInt32 httTxStatus;
    UInt8  mgmtTxSeq;                      // 管理帧 HTT 描述符序号
    bool   rxPumpRunning;                 // protected by stateQueueLock
    bool   rxPumpRestartPending;           // start request observed while pump is exiting
    bool   feedingFrames;                   // feedStagedScanFrames 重入保护
    bool   joinTriggerPending;              // 待触发的 end_scan（选 BSS → AUTH）
    bool   joinTriggered;                   // 本次连接请求已经触发过 end_scan
    UInt32 joinNextAllowedTick;             // 下次允许触发连接的 tick（≥10 s 间隔）
    UInt32 joinTriggerChecks;               // checkJoinTrigger 被调用次数（诊断）
    UInt32 joinTargetMisses;                // ic_tree 里没找到目标 AP 的次数（诊断）
    // M1d80：目标 BSS 取证 —— 回答"认证阶段到底有没有听到目标 AP"。
    // 若 AUTH 期间 joinTargetBeaconsAuth 不涨：我们不在它的信道上（或根本收不到）；
    // 若涨了却没有 joinTargetAuthResp：发侧/AP 侧问题，不是信道。
    UInt32 joinTargetFrames;                // 与 ic_bss 同 BSSID 的管理帧总数
    UInt32 joinTargetFramesAuth;            // 其中在 net80211 AUTH 状态收到的
    UInt32 joinTargetBeaconsAuth;           // AUTH 期间来自目标 BSS 的信标（subtype 0x80）
    UInt32 joinTargetAuthResp;              // 来自目标 BSS 的认证响应（subtype 0xb0）
    UInt32 joinTargetChan;                  // 连接时 ic_bss->ni_chan（下发给固件的信道）
    UInt32 joinTargetLastChannel;           // 最近一帧目标 BSS 管理帧的到达信道
    UInt32 joinTargetLastSnr;
    UInt32 joinTargetLastSubtype;
    UInt32 joinTriggerCount;                // 实际触发 end_scan 的次数（诊断）
    UInt32 newstateCalls;                   // ath_newstate 被调用总次数（诊断）
    UInt32 newstateScanCalls;               // 其中 nstate==SCAN 的次数（诊断）
    UInt32 newstateSoftcMiss;               // if_softc 取不到的次数（诊断）
    UInt32 newstateLastState;               // 最近一次收到的 nstate（诊断）
    UInt32 scanTimerFires;                  // 扫描节拍触发次数（判断定时器是否还在跑）
    UInt32 macReconfigAcks;                 // 已为 MAC 重配置补发的 DRIVER_READY 次数
    UInt32 macReconfigNextTick;             // 下次允许补发的 tick
    bool   hasJoinTarget();                 // ic_tree 里是否已有目标 AP
    void   checkJoinTrigger();              // 1 Hz 检查是否需要触发连接
    void   kickJoinTrigger() override;      // WCL 接受连接请求后的直接回调
    thread_call_t rxCall;
    UInt32 rxPumpEvents, rxPumpErrors;
    Ath10kDMABuffer txFrameBuffer;         // 帧负载（2048）
    Ath10kDMABuffer txFragBuffer;          // fragment 数组（16）
    Ath10kDMABuffer txPacketBuffer;        // HTT TX 描述符（256）
    static constexpr UInt32 kDataTxSlots = 4;
    struct DataTxBuffers {
        Ath10kDMABuffer payload;
        Ath10kDMABuffer fragments;
        Ath10kDMABuffer command;
    };
    struct DataTxSlot {
        bool owned = false;
        bool complete = false;
        UInt16 id = 0;
        UInt16 ceNext = 0;
        UInt32 length = 0;
        UInt32 status = 0;
        UInt64 startAbs = 0;
    };
    DataTxBuffers dataTxBuffers[kDataTxSlots];
    DataTxSlot dataTxSlots[kDataTxSlots];
    volatile SInt32 dataTxPending;
    UInt32 dataTxSlotDrops;
    UInt32 dataTxOldestMs;
    bool dataTxStallLogged;
    bool dataTxRecoveryRequested;
    // M1d133：每次 WCL 请求代次变化就复位本请求的扫描轮数预算。
    // 原来 scanRequestSeen 依赖 ic_wcl_scan_requested 的 0→1 边沿，
    // 连续请求会被合并，第 3 次起被 kScanMaxRoundsPerReq 丢弃。
    Ath10k::ScanRequestBudget scanBudget;
    UInt32 scanRounds;                     // 已完成的 WMI 扫描轮数
    UInt32 scanFeedAttempts;               // 尝试喂给 net80211 的管理帧
    UInt32 scanFeedOk;                     // 成功进入 ieee80211_input 的帧
    UInt32 scanFeedSkipped;                // 因状态不是 SCAN 而跳过的帧
    UInt32 scanNodes;                      // 最近一轮结束时的 ic_tree 节点数
    UInt32 scanDoneEvents;                 // 已发出的 SCAN_DONE 事件数
    const char *scanFeedStatus;            // M1-c3 状态串（写入属性）
    bool   driverReadySent;                // DRIVER_READY 是否已发给 WCL

    // 扫描线程只负责把帧拷进这个暂存区；真正喂给 net80211 的动作
    // 统一在 workloop 上执行（WCL 的 BEACON / SCAN_DONE 回调假设 RX 上下文）。
    // M1d134：32 帧在真机（12+ 个 BSS、每 AP 多条 beacon/probe resp）会被
    // 撑满，stageScanFrame() 直接丢弃溢出帧，目标 SSID 的 beacon 可能因此
    // 进不了 ic_tree（真机：ath10k-scan-stage-overflow=41，扫描列表里没有
    // 「铁塔之巅」）。128 帧约 132 KB，给常见环境留 4 倍余量。
    static constexpr UInt32 kScanStageMaxFrames  = 128;
    static constexpr UInt32 kScanStageFrameBytes = 1024;
    struct ScanStageFrame {
        UInt16 length;
        UInt32 channel;                    // 信道号（不是 MHz，见 mgmtChannel 注释）
        UInt32 snr;
        UInt8  data[kScanStageFrameBytes];
    };
    ScanStageFrame scanStage[kScanStageMaxFrames];
    UInt32 scanStageCount;                 // 本轮暂存的帧数
    UInt32 scanStageOverflow;              // 因容量/长度被丢弃的帧数

    // ---- 异步 bring-up ----
    thread_call_t bringUpCall;             // 延迟执行 bring-up 的 thread call
    volatile bool bringUpRunning;          // bring-up 是否正在执行
    volatile bool shuttingDown;            // 正在拆除，bring-up 应尽快退出

    // 占位 MAC：M1-b2 拿到 WMI READY 的 target MAC 后替换
    uint8_t placeholderMac[IEEE80211_ADDR_LEN];
};

#endif /* Ath10kHal_hpp */
