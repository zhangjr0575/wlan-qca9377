// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 AirportAth10k contributors

#include "AirportAth10k.hpp"
#include "AirportAth10kInterface.hpp"

#include <Airport/apple80211_var.h>
#include <IOKit/IOLib.h>
#include <libkern/version.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOGatedOutputQueue.h>
#include <sys/kpi_mbuf.h>

using namespace Ath10kCore;

#define super IO80211Controller
OSDefineMetaClassAndStructors(AirportAth10k, IO80211Controller);

namespace {

// QCA6174/QCA9377 共享的寄存器偏移（来自 Ath10kMac/Ath10kTarget.hpp）。
static constexpr UInt32 kRtcSocBase       = 0x00000800;
static constexpr UInt32 kSocChipIdOffset  = 0x000000f0;
static constexpr UInt32 kFwIndicator      = 0x0003a028;

static constexpr UInt8 kPlaceholderMac[6] = {0x02, 0x41, 0x54, 0x48, 0x0a, 0x01};

} // namespace

bool AirportAth10k::init(OSDictionary *properties) {
    if (!super::init(properties)) return false;
    return true;
}

void AirportAth10k::free() {
    unmapBar0();
    super::free();
}

IOService *AirportAth10k::probe(IOService *provider, SInt32 *score) {
    super::probe(provider, score);
    // 本 target 使用 macOS 14 的 legacy IO80211 头文件，不能安全运行在
    // Sequoia 15.x（Darwin 24+）。Sequoia 构建必须使用 WCL/IO80211FAMILY_V2。
    if (version_major >= 24) {
        IOLog("AirportAth10k: legacy build refuses to attach on Darwin %d; "
              "use the Sequoia/WCL target\n", version_major);
        return nullptr;
    }
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;

    const UInt16 vendor = pci->configRead16(kIOPCIConfigVendorID);
    const UInt16 device = pci->configRead16(kIOPCIConfigDeviceID);
    const UInt16 subVendor = pci->configRead16(kIOPCIConfigSubSystemVendorID);
    const UInt16 subDevice = pci->configRead16(kIOPCIConfigSubSystemID);

    IOLog("AirportAth10k: probe vendor=%04x device=%04x subsystem=%04x:%04x\n",
          vendor, device, subVendor, subDevice);

    if (vendor != Ath10kCore::kVendorAtheros || device != Ath10kCore::kDeviceQca9377) {
        return nullptr;
    }
    // 只附着到已验证的 Samsung 板卡。其他 QCA9377 需要自己的 board data，
    // 不能复用 144d:4133 的校准数据。
    if (subVendor != Ath10kCore::kSubsystemVendorSamsung ||
        subDevice != Ath10kCore::kSubsystemDeviceSamsung) {
        IOLog("AirportAth10k: unsupported subsystem; refusing to attach\n");
        return nullptr;
    }
    if (score) *score += 1000;
    return this;
}

bool AirportAth10k::start(IOService *provider) {
    if (!super::start(provider)) return false;

    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) {
        IOLog("AirportAth10k: provider is not IOPCIDevice\n");
        super::stop(provider);
        return false;
    }
    if (!fPci->open(this)) {
        IOLog("AirportAth10k: failed to open PCI provider\n");
        fPci = nullptr;
        super::stop(provider);
        return false;
    }
    fPci->setMemoryEnable(true);

    readIdentity();
    if (!mapBar0()) {
        IOLog("AirportAth10k: BAR0 mapping failed\n");
        fPci->close(this);
        fPci = nullptr;
        super::stop(provider);
        return false;
    }

    fChipId = readRegister32(kRtcSocBase + kSocChipIdOffset);
    fChipRevision = static_cast<UInt8>((fChipId >> 8) & 0x0f);
    const UInt32 fwIndicator = readRegister32(kFwIndicator);

    IOLog("AirportAth10k: chipId=0x%08x revision=%u fw-indicator=0x%08x BAR0=%p len=0x%llx\n",
          fChipId, fChipRevision, fwIndicator, fBar0,
          static_cast<unsigned long long>(fBar0Length));

    if (fChipId == 0xffffffffu) {
        IOLog("AirportAth10k: chip ID read failed; refusing to attach\n");
        unmapBar0();
        fPci->close(this);
        fPci = nullptr;
        super::stop(provider);
        return false;
    }

    // 真实 MAC 在 M1 从 OTP/firmware 读取。这里的占位地址只用于让
    // IO80211 对象可创建；在 skeleton 关闭时不会启用接口。
    for (unsigned i = 0; i < 6; ++i) fMac.bytes[i] = kPlaceholderMac[i];
    fMacValid = true;

    const OSObject *enabled = getProperty("Ath10kSkeletonEnabled");
    const bool skeleton = enabled && (enabled == kOSBooleanTrue);

    if (skeleton) {
        if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fNetIf), true)) {
            IOLog("AirportAth10k: attachInterface failed\n");
            unmapBar0();
            fPci->close(this);
            fPci = nullptr;
            super::stop(provider);
            return false;
        }
        fInterfaceAttached = true;
        setLinkStatus(kIONetworkLinkValid);
        IOLog("AirportAth10k: IO80211 skeleton interface attached (NOT functional)\n");
    } else {
        IOLog("AirportAth10k: compile-only skeleton; set Ath10kSkeletonEnabled=true to attach\n");
    }

    registerService();
    return true;
}

void AirportAth10k::stop(IOService *provider) {
    if (fInterfaceAttached && fNetIf) {
        detachInterface(fNetIf, true);
        fNetIf = nullptr;
        fInterfaceAttached = false;
    }
    if (fPci) {
        fPci->close(this);
        fPci = nullptr;
    }
    unmapBar0();
    super::stop(provider);
}

bool AirportAth10k::mapBar0() {
    if (!fPci) return false;
    fBar0Map = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!fBar0Map) return false;
    fBar0Length = fBar0Map->getLength();
    fBar0 = reinterpret_cast<volatile UInt8 *>(fBar0Map->getVirtualAddress());
    return fBar0 != nullptr && fBar0Length >= 0x40000;
}

void AirportAth10k::unmapBar0() {
    if (fBar0Map) {
        fBar0Map->release();
        fBar0Map = nullptr;
    }
    fBar0 = nullptr;
    fBar0Length = 0;
}

UInt32 AirportAth10k::readRegister32(UInt32 offset) const {
    if (!fBar0 || offset + 4 > fBar0Length) return 0xffffffffu;
    const UInt32 value = OSReadLittleInt32(const_cast<UInt8 *>(fBar0 + offset), 0);
    OSSynchronizeIO();
    return value;
}

void AirportAth10k::readIdentity() {
    if (!fPci) return;
    fVendorId = fPci->configRead16(kIOPCIConfigVendorID);
    fDeviceId = fPci->configRead16(kIOPCIConfigDeviceID);
    fSubsystemVendorId = fPci->configRead16(kIOPCIConfigSubSystemVendorID);
    fSubsystemId = fPci->configRead16(kIOPCIConfigSubSystemID);
    fRevisionId = fPci->configRead8(kIOPCIConfigRevisionID);
}

IONetworkInterface *AirportAth10k::createInterface() {
    AirportAth10kInterface *netif = new AirportAth10kInterface;
    if (!netif) return nullptr;
    if (!netif->init(this)) {
        netif->release();
        return nullptr;
    }
    return netif;
}

bool AirportAth10k::configureInterface(IONetworkInterface *netif) {
    if (!super::configureInterface(netif)) return false;
    netif->setProperty("IOModel", "Qualcomm Atheros QCA9377");
    netif->setProperty("IOUserVisibleName", "AirportAth10k");
    return true;
}

IOReturn AirportAth10k::getHardwareAddress(IOEthernetAddress *addr) {
    if (!addr) return kIOReturnBadArgument;
    if (!fMacValid) return kIOReturnNotReady;
    for (unsigned i = 0; i < 6; ++i) addr->bytes[i] = fMac.bytes[i];
    return kIOReturnSuccess;
}

IOReturn AirportAth10k::enable(IONetworkInterface *netif) {
    if (!fInterfaceAttached) return kIOReturnNotReady;
    setLinkStatus(kIONetworkLinkValid);
    return kIOReturnSuccess;
}

IOReturn AirportAth10k::disable(IONetworkInterface *netif) {
    setLinkStatus(0);
    return kIOReturnSuccess;
}

UInt32 AirportAth10k::outputPacket(mbuf_t packet, void *param) {
    if (packet) mbuf_freem(packet);
    return kIOReturnOutputDropped;
}

SInt32 AirportAth10k::apple80211Request(unsigned int request_type, int request_number,
                                         IO80211Interface *interface, void *data) {
    (void)interface;
    if (!data) return kIOReturnBadArgument;

    const bool get = request_type == SIOCGA80211;
    const bool set = request_type == SIOCSA80211;
    if (!get && !set) return kIOReturnUnsupported;

    switch (request_number) {
        case APPLE80211_IOC_STATE: {
            if (!get) return kIOReturnUnsupported;
            auto *sd = static_cast<apple80211_state_data *>(data);
            sd->version = APPLE80211_VERSION;
            sd->state = 0; // 初始化/未连接
            return kIOReturnSuccess;
        }
        case APPLE80211_IOC_POWER: {
            auto *pd = static_cast<apple80211_power_data *>(data);
            if (get) {
                pd->version = APPLE80211_VERSION;
                pd->num_radios = 1;
                pd->power_state[0] = 1;
            }
            return kIOReturnSuccess;
        }
        case APPLE80211_IOC_CARD_CAPABILITIES: {
            if (!get) return kIOReturnUnsupported;
            auto *cd = static_cast<apple80211_capability_data *>(data);
            zeroBytes(cd, sizeof(*cd));
            cd->version = APPLE80211_VERSION;
            // 只宣告 WPA2/TKIP MIC；不宣告 WPA3/PMF/HOSTAP/IBSS/WOW。
            cd->capabilities[1] |= 1 << (APPLE80211_CAP_WPA2 - 8);
            cd->capabilities[1] |= 1 << (APPLE80211_CAP_TKIPMIC - 8);
            return kIOReturnSuccess;
        }
        case APPLE80211_IOC_SUPPORTED_CHANNELS: {
            if (!get) return kIOReturnUnsupported;
            auto *cd = static_cast<apple80211_sup_channel_data *>(data);
            zeroBytes(cd, sizeof(*cd));
            cd->version = APPLE80211_VERSION;
            UInt32 count = 0;
            for (UInt32 i = 0; i < kScanPlanCount && count < APPLE80211_MAX_CHANNELS; ++i) {
                const bool five = kScanPlan[i].channel > 14;
                cd->supported_channels[count].version = APPLE80211_VERSION;
                cd->supported_channels[count].channel = kScanPlan[i].channel;
                cd->supported_channels[count].flags =
                    (five ? APPLE80211_C_FLAG_5GHZ : APPLE80211_C_FLAG_2GHZ) |
                    APPLE80211_C_FLAG_ACTIVE | APPLE80211_C_FLAG_20MHZ;
                ++count;
            }
            cd->num_channels = count;
            return kIOReturnSuccess;
        }
        case APPLE80211_IOC_PHY_MODE: {
            if (!get) return kIOReturnUnsupported;
            auto *pd = static_cast<apple80211_phymode_data *>(data);
            pd->version = APPLE80211_VERSION;
            pd->phy_mode = APPLE80211_MODE_11A | APPLE80211_MODE_11B |
                           APPLE80211_MODE_11G | APPLE80211_MODE_11N |
                           APPLE80211_MODE_11AC;
            pd->active_phy_mode = APPLE80211_MODE_AUTO;
            return kIOReturnSuccess;
        }
        case APPLE80211_IOC_OP_MODE: {
            if (!get) return kIOReturnUnsupported;
            auto *od = static_cast<apple80211_opmode_data *>(data);
            od->version = APPLE80211_VERSION;
            od->op_mode = APPLE80211_M_STA;
            return kIOReturnSuccess;
        }
        case APPLE80211_IOC_CHANNEL: {
            if (!get) return kIOReturnUnsupported;
            auto *ch = static_cast<apple80211_channel_data *>(data);
            zeroBytes(ch, sizeof(*ch));
            ch->version = APPLE80211_VERSION;
            return kIOReturnSuccess;
        }
        case APPLE80211_IOC_SSID:
        case APPLE80211_IOC_BSSID:
        case APPLE80211_IOC_RSSI:
        case APPLE80211_IOC_NOISE:
            return 6; // 未关联
        case APPLE80211_IOC_SCAN_RESULT:
            return 12; // 空缓存
        case APPLE80211_IOC_SCAN_REQ:
        case APPLE80211_IOC_ASSOCIATE:
        case APPLE80211_IOC_DISASSOCIATE:
        case APPLE80211_IOC_CIPHER_KEY:
        case APPLE80211_IOC_RSN_IE:
            return kIOReturnUnsupported; // M2/M3 实现
        default:
            return kIOReturnUnsupported;
    }
}