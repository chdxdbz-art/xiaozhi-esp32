#pragma once

#include <string>

namespace astro {

// 查询指定日期（YYYY-MM-DD）的北京时间 12:00 行运星历，并自动比对用户本命盘紧相位。
// date_str 为空时自动使用设备当前北京时间日期。
std::string GetDailyTransit(const std::string& date_str = "");

// 查询指定月份（YYYY-MM）的天象汇总：慢行星走势、新满月、行星换座、逆行/顺行及本命关键触发窗口。
// ym_str 为空时自动使用设备当前北京时间月份。
std::string GetMonthlyTransit(const std::string& ym_str = "");

}  // namespace astro
