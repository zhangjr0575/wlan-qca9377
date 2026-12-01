// SPDX-License-Identifier: GPL-3.0-or-later
#include "AirportAth10kSkywalkInterface.hpp"
#include <IOKit/IOLib.h>

#define super IO80211InfraProtocol
OSDefineMetaClassAndStructors(AirportAth10kSkywalkInterface, IO80211InfraProtocol);

bool AirportAth10kSkywalkInterface::init() {
    return super::init();
}

bool AirportAth10kSkywalkInterface::init(IOService *provider, const uint8_t mac[6]) {
    if (!IO80211InfraInterface::init()) return false;
    if (!provider || !mac) return false;
    ether_addr address = {};
    for (unsigned i = 0; i < 6; ++i) {
        address.octet[i] = mac[i];
        fMac[i] = mac[i];
    }
    return IO80211SkywalkInterface::init(provider, &address);
}

bool AirportAth10kSkywalkInterface::start(IOService *provider) {
    return IO80211InfraInterface::start(provider);
}

void AirportAth10kSkywalkInterface::stop(IOService *provider) {
    IO80211InfraInterface::stop(provider);
}

void AirportAth10kSkywalkInterface::free() {
    super::free();
}

void AirportAth10kSkywalkInterface::setStationMac(const uint8_t mac[6]) {
    if (mac) for (unsigned i = 0; i < 6; ++i) fMac[i] = mac[i];
}

void AirportAth10kSkywalkInterface::setLinkState(bool up, uint32_t channel) {
    fUp = up;
    fChannel = channel;
}

IOReturn AirportAth10kSkywalkInterface::setMacAddress(ether_addr &addr) {
    for (unsigned i = 0; i < 6; ++i) fMac[i] = addr.octet[i];
    return kIOReturnSuccess;
}

IOReturn AirportAth10kSkywalkInterface::getCHANNEL(apple80211_channel_data *data) {
    if (!data) return kIOReturnBadArgument;
    bzero(data, sizeof(*data));
    data->version = 1;
    if (fChannel) {
        data->channel.version = 1;
        data->channel.channel = static_cast<uint16_t>(fChannel);
    }
    return kIOReturnSuccess;
}

IOReturn AirportAth10kSkywalkInterface::getPOWERSAVE(apple80211_powersave_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getTXPOWER(apple80211_txpower_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getRATE(apple80211_rate_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getOP_MODE(apple80211_opmode_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getRSSI(apple80211_rssi_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getSUPPORTED_CHANNELS(apple80211_sup_channel_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getGUARD_INTERVAL(apple80211_guard_interval_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getMCS(apple80211_mcs_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getPOWER_DEBUG_INFO(apple80211_power_debug_info*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getHT_CAPABILITY(apple80211_ht_capability*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getMCS_VHT(apple80211_mcs_vht_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getCHANNELS_INFO(apple80211_channels_info*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getVHT_CAPABILITY(apple80211_vht_capability*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getROAM_PROFILE(apple80211_roam_profile_all_bands*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getCHIP_COUNTER_STATS(apple80211_chip_stats*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getDBG_GUARD_TIME_PARAMS(apple80211_dbg_guard_time_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getLEAKY_AP_STATS_MODE(apple80211_leaky_ap_setting*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getCOUNTRY_CHANNELS(apple80211_country_channel_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getPRIVATE_MAC(apple80211_private_mac_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getRANGING_ENABLE(apple80211_ranging_enable_request_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getRANGING_START(apple80211_ranging_start_request_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getAWDL_RSDB_CAPS(apple80211_rsdb_capability*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getTKO_PARAMS(apple80211_tko_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getTKO_DUMP(apple80211_tko_dump*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getHW_SUPPORTED_CHANNELS(apple80211_sup_channel_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getBTCOEX_PROFILE(apple80211_btcoex_profile*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getBTCOEX_PROFILE_ACTIVE(apple80211_btcoex_profile_active_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getTRAP_INFO(apple80211_trap_info_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getTHERMAL_INDEX(apple80211_thermal_index_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getMAX_NSS_FOR_AP(apple80211_btcoex_max_nss_for_ap_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getBTCOEX_2G_CHAIN_DISABLE(apple80211_btcoex_2g_chain_disable*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getPOWER_BUDGET(apple80211_power_budget_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getOFFLOAD_TCPKA_ENABLE(apple80211_offload_tcpka_enable_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getRANGING_CAPS(apple80211_ranging_capabilities_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getLQM_CONFIG(apple80211_lqm_config_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getTRAP_CRASHTRACER_MINI_DUMP(apple80211_trap_mini_dump_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getBEACON_INFO(apple80211_beacon_info_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getCHIP_POWER_RANGE(apple80211_chip_power_limit*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getNSS(apple80211_nss_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getCHIP_DIAGS(appl80211_chip_diags_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getHP2P_CTRL(apple80211_hp2p_ctrl*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getBSS_BLACKLIST(bss_blacklist*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getTXRX_CHAIN_INFO(apple80211_txrx_chain_info*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getMIMO_STATUS(apple80211_mimo_status*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getCUR_PMK(apple80211_pmk*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getDYNSAR_DETAIL(apple80211_dynsar_detail*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getCOUNTRY_CHANNELS_INFO(apple80211_channels_info*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getLQM_SUMMARY(apple80211_lqm_summary*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getSLOW_WIFI_FEATURE_ENABLED(apple80211_slow_wifi_feature_enabled*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getTIMESYNC_INFO(apple80211_timesync_info*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getSENSING_DATA(apple80211_sensing_data_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWCL_FW_HOT_CHANNELS(apple80211_fw_hot_channels*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWCL_LOW_LATENCY_INFO(apple80211_low_latency_info*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWCL_BSS_INFO(apple80211_beacon_msg*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWCL_TRAFFIC_COUNTERS(apple80211_wcl_traffic_counters*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWCL_GET_TX_BLANKING_STATUS(unsigned int*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getHE_COUNTERS(apple80211_he_counters_ctl*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWCL_CHANNELS_INFO(apple80211ChannelInfo*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getRSN_XE(apple80211_rsn_xe_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getSIB_COEX_STATUS(apple80211_sib_coex_status*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWIFI_BT_5G_POLICY(apple80211_wifi_bt_5g_policy_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWCL_EXTENDED_BSS_INFO(apple80211_extended_bss_info*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWCL_LOW_LATENCY_INFO_STATS(apple80211_wcl_low_latency_stats*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWCL_BGSCAN_CACHE_RESULT(apple80211_bgscan_cached_network_data_list*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWCL_WNM_OFFLOAD(apple80211_wcl_wnm_offload_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getWIFI_NOISE_PER_ANT(apple80211_noise_per_ant_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getFW_CLOCK_INFO(apple80211_fw_clock_info*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getTIMESYNC_STATS(apple80211_timesync_stats*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::getSYSTEM_SLEEP_CONFIG(apple80211_system_sleep_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setCIPHER_KEY(apple80211_key*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setCHANNEL(apple80211_channel_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setPOWERSAVE(apple80211_powersave_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setTXPOWER(apple80211_txpower_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setRATE(apple80211_rate_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setIBSS_MODE(apple80211_network_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setAP_MODE(apple80211_apmode_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setIE(apple80211_ie_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWOW_TEST(apple80211_wow_test_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setCLEAR_PMKSA_CACHE(void*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setVIRTUAL_IF_CREATE(apple80211_virt_if_create_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setHT_CAPABILITY(apple80211_ht_capability*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setOFFLOAD_ARP(apple80211_offload_arp_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setOFFLOAD_NDP(apple80211_offload_ndp_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setGAS_REQ(apple80211_gas_query_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setVHT_CAPABILITY(apple80211_vht_capability*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setROAM_PROFILE(apple80211_roam_profile_all_bands*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setDBG_GUARD_TIME_PARAMS(apple80211_dbg_guard_time_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setLEAKY_AP_STATS_MODE(apple80211_leaky_ap_setting*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setPRIVATE_MAC(apple80211_private_mac_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setRESET_CHIP(apple80211_reset_command*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setCRASH(apple80211_crash_command*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setRANGING_ENABLE(apple80211_ranging_enable_request_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setRANGING_START(apple80211_ranging_start_request_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setRANGING_AUTHENTICATE(apple80211_ranging_authenticate_request_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setTKO_PARAMS(apple80211_tko_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setBTCOEX_PROFILE(apple80211_btcoex_profile*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setBTCOEX_PROFILE_ACTIVE(apple80211_btcoex_profile_active_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setTHERMAL_INDEX(apple80211_thermal_index_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setBTCOEX_2G_CHAIN_DISABLE(apple80211_btcoex_2g_chain_disable*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setPOWER_BUDGET(apple80211_power_budget_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setOFFLOAD_TCPKA_ENABLE(apple80211_offload_tcpka_enable_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setLQM_CONFIG(apple80211_lqm_config_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setDYNAMIC_RSSI_WINDOW_CONFIG(apple80211_dynamic_rssi_window_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setUSB_HOST_NOTIFICATION(apple80211_usb_host_notification_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setHP2P_CTRL(apple80211_hp2p_ctrl*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setBSS_BLACKLIST(bss_blacklist*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setSET_PROPERTY(apple80211_set_property_unserialized_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setROAM_CACHE_UPDATE(apple80211_roam_cache_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setPM_MODE(apple80211_pm_mode*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setSET_WIFI_ASSERTION_STATE(apple80211_wifi_assertion_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setREALTIME_QOS_MSCS(apple80211_state_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setSENSING_ENABLE(apple80211_sensing_enable_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setSENSING_DISABLE(apple80211_sensing_disable_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::set6G_MODE(apple80211_6G_mode*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_LEAVE_NETWORK(apple80211_leave_network*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_REASSOC(apple80211_reassoc*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_SET_ROAM_LOCK(apple80211_set_roam_lock*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_LEGACY_ROAM_PROFILE_CONFIG(apple80211_legacy_roam_profile_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_ROAM_PROFILE_CONFIG(apple80211_roam_profile_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_ROAM_USER_CACHE(apple80211_user_roam_cache*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_SCAN_ABORT(void*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_REAL_TIME_MODE(apple80211_wcl_real_time_mode*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_ARP_MODE(apple80211_wcl_arp_mode*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_JOIN_ABORT(void*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_TRIGGER_CC(triggerCC*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_SCAN_REQ(apple80211ScanRequest*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_ASSOCIATE(apple80211AssocCandidates*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_QOS_PARAMS(apple80211_wcl_qos_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_LINK_UP_DONE(void*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_SET_SCAN_HOME_AWAY_TIME(scanHomeAndAwayTime*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setVOICE_IND_STATE(apple80211_voice_ind_state*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_LINK_STATE_UPDATE(apple80211_wcl_update_link_state*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setRSN_XE(apple80211_rsn_xe_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWIFI_BT_5G_POLICY(apple80211_wifi_bt_5g_policy_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_ULOFDMA_STATE(apple80211_wcl_ulofdma_state*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_ACTION_FRAME(apple80211_wcl_action_frame*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setGAS_ABORT(void*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setOS_FEATURE_FLAGS(apple80211_feature_flags*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setDHCP_RENEWAL_DATA(apple80211_dhcp_renewal_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setBATTERY_POWERSAVE_CONFIG(apple80211_battery_ps_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMIMO_CONFIG(apple80211_mimo_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_CONFIG_BG_MOTIONPROFILE(apple80211_bg_motion_profile*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_CONFIG_BG_NETWORK(apple80211_bg_network*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_CONFIG_BGSCAN(apple80211_bg_scan*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_CONFIG_BG_PARAMS(apple80211_bg_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setPOWER_PROFILE(apple80211_power_profile*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setHEARTBEAT(void*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setINTERFACE_SETTING(apple80211_interface_setting*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setBYPASS_TX_POWER_CAP(apple80211_bypass_tx_power_cap*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setFACETIME_WIFICALLING_PARAMS(apple80211_facetime_wificalling_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setIPV4_PARAMS(apple80211_ipv4_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_WNM_OPS(apple80211_wcl_wnm_config_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_WNM_OFFLOAD(apple80211_wcl_wnm_offload_t*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_LIMITED_AGGREGATION(apple80211_limited_aggregation_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_BCN_MUTE_CONFIG(apple80211_bcn_mute_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setEAP_FILTER_CONFIG(apple80211_eap_filter_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWOW_LOW_POWER_MODE(apple80211_wow_low_power_mode*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setDUAL_POWER_MODE(apple80211_dual_power_mode_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_UPDATE_FAST_LANE(apple80211_fastlane*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_ASSOCIATED_SLEEP(apple80211_associated_sleep_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setCONGESTION_CTRL_IND(apple80211_congestion_control_indication*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setSTAND_ALONE_MODE_STATE(apple80211_standalone_state*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setIPV6_PARAMS(apple80211_ipv6_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setINFRA_ENUMERATED(apple80211_infra_enumerated*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setLMTPC_CONFIG(apple80211_lmtpc_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setTRAFFIC_ENG_PARAMS(apple80211_traffic_eng_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setLE_SCAN_PARAM(apple80211_le_scan_params*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setTIMESYNC_GPIO(apple80211_timesync_gpio*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setHOST_CLOCK_INFO(apple80211_host_clock_info*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setFW_CLOCK_SOURCE(apple80211_fw_clock_source*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setTIMESYNC_TX_POLICY(apple80211_timesync_tx_policy*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setTIMESYNC_RX_POLICY(apple80211_timesync_rx_policy*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setTIMESTAMPING_EN(apple80211_timestamping_en*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setWCL_SOI_CONFIG(appl80211_sleep_on_inactivity_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMWS_TIME_SHARING_WIFI_ENH(apple80211_mws_time_sharing*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMWS_WIFI_TYPE_7_BITMAP_WIFI_ENH(apple80211_mws_wifi_channel_bitmap*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMWS_COEX_BITMAP_WIFI_ENH(apple80211_mws_wifi_channel_bitmap*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMWS_DISABLE_OCL_BITMAP_WIFI_ENH(apple80211_mws_wifi_channel_bitmap*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMWS_RFEM_CONFIG_WIFI_ENH(apple80211_mws_rfem_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMWS_ASSOC_PROTECTION_BITMAP_WIFI_ENH(apple80211_mws_wifi_channel_bitmap*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMWS_SCAN_FREQ_WIFI_ENH(apple80211_mws_scan_freq*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMWS_SCAN_FREQ_MODE_WIFI_ENH(apple80211_mws_scan_freq_mode*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMWS_CONDITION_ID_BITMAP_WIFI_ENH(apple80211_mws_condition_id_config*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMWS_ANTENNA_SELECTION_WIFI_ENH(apple80211_mws_antenna_selection*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setNDD_REQ(apple80211_ndd_data*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setDBRG_ENTROPY(apple80211_drbg_entropy*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setSDB_ENABLE(apple80211_sdb_enable*) { return kIOReturnUnsupported; }
IOReturn AirportAth10kSkywalkInterface::setMWS_ACCESSORY_POWER_LIMIT_WIFI_ENH(apple80211_mws_accessory_power_limit*) { return kIOReturnUnsupported; }

IOReturn AirportAth10kSkywalkInterface::getHW_ADDR(apple80211_hw_mac_address*) { return kIOReturnUnsupported; }
