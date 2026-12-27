#pragma once

#include <string>

namespace astro {

struct BirthProfile {
    std::string birth_dt;  // "YYYY-MM-DD" 或 "YYYY-MM-DD HH:MM"（默认北京时间 UTC+8）
    std::string city;      // 可选城市名（如 "杭州"、"北京"）
    double lat = 999.0;    // 北纬为正，999 表示未指定
    double lon = 999.0;    // 东经为正，999 表示未指定
};

// 解析常见城市名到经纬度，找不到返回 false
bool LookupCityCoords(const std::string& city, double& out_lat, double& out_lon);

// 校验出生日期字符串是否合法（支持 "YYYY-MM-DD" 或 "YYYY-MM-DD HH:MM"）
bool ValidateBirthDateTime(const std::string& birth_dt);

// 计算任意人的本命盘核心坐标（十大行星 + 北交点；提供时刻和地点时额外计算 Asc 上升与 MC 天顶）
std::string GetNatalSummary(const BirthProfile& profile);

// 查询指定日期（YYYY-MM-DD，空串为当前北京时间）的行运星历，并动态计算与指定本命盘的紧相位
std::string GetDailyTransit(const std::string& date_str, const BirthProfile& profile);

// 查询指定月份（YYYY-MM，空串为当前北京时间）的天象汇总，并动态比对指定本命盘
std::string GetMonthlyTransit(const std::string& ym_str, const BirthProfile& profile);

}  // namespace astro
