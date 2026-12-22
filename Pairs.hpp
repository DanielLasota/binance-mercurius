#pragma once

#include <span>
#include <string_view>

struct Market {
    std::string_view endpoint, prefix;
    std::span<const std::string_view> pairs;
};

inline constexpr std::string_view spotPairs[] = {
    "BTCUSDT", "ETHUSDT", "INITUSDT", "USDCUSDT", "SOLUSDT", "HOMEUSDT",
    "STRKUSDT", "XRPUSDT", "BMTUSDT", "ZECUSDT", "DOGEUSDT", "WLDUSDT",
    "BNBUSDT", "ONDOUSDT", "USD1USDT", "MIRAUSDT", "NVDABUSDT", "NEARUSDT",
    "LTCUSDT", "GTCUSDT", "UUSDT", "SUIUSDT", "XPLUSDT", "SOXLBUSDT",
    "LINKUSDT", "UNIUSDT", "EDENUSDT", "SKYUSDT", "HYPEUSDT", "FRAXUSDT",
    "TRXUSDT", "PUMPUSDT", "KATUSDT", "ZKCUSDT", "BCHUSDT", "ENAUSDT",
    "NILUSDT", "ANTBUSDT", "INJUSDT", "AVAXUSDT", "CFGUSDT", "MEMEUSDT",
    "MMTUSDT", "SOXSBUSDT", "ADAUSDT", "TAOUSDT", "PEPEUSDT", "SNDKBUSDT",
    "AVAUSDT",
};

inline constexpr std::string_view usdmPairs[] = {
    "INITUSDT", "HOMEUSDT", "SKYAIUSDT", "ETHUSDT", "BTCUSDT", "BTWUSDT",
    "ZECUSDT", "HYPEUSDT", "FRAXUSDT", "SOLUSDT", "FIGHTUSDT", "BMTUSDT",
    "POWERUSDT", "ONDOUSDT", "XRPUSDT", "STRKUSDT", "RIVERUSDT", "KATUSDT",
    "1000PEPEUSDT", "WLDUSDT", "OUSDT", "GTCUSDT", "EDENUSDT", "ENAUSDT",
    "BNBUSDT", "PIEVERSEUSDT", "JELLYJELLYUSDT", "GWEIUSDT", "VVVUSDT", "DOGEUSDT",
    "USELESSUSDT", "MIRAUSDT", "ALGOUSDT", "TAOUSDT", "TRUMPUSDT", "GRIFFAINUSDT",
    "BCHUSDT", "TRUSTUSDT", "NEARUSDT", "MMTUSDT", "SUIUSDT", "ARBUSDT",
    "EDGEUSDT", "FFUSDT", "XMRUSDT", "ICNTUSDT", "UNIUSDT", "WLFIUSDT",
    "EVAAUSDT",
};

inline constexpr std::string_view coinmPairs[] = {
    "ETHUSD_PERP", "BTCUSD_PERP", "SOLUSD_PERP", "DOGEUSD_PERP", "BNBUSD_PERP", "XRPUSD_PERP",
    "LINKUSD_PERP", "LTCUSD_PERP", "ADAUSD_PERP", "SUIUSD_PERP", "BCHUSD_PERP", "XLMUSD_PERP",
    "UNIUSD_PERP", "NEARUSD_PERP", "AAVEUSD_PERP", "AVAXUSD_PERP", "DOTUSD_PERP", "TRXUSD_PERP",
    "FILUSD_PERP", "ETCUSD_PERP",
};

inline constexpr Market markets[] = {
    {"spot-ws", "spot", spotPairs},
    {"usdm-ws", "usdMFutures", usdmPairs},
    {"coinm-ws", "coinMFutures", coinmPairs},
};
