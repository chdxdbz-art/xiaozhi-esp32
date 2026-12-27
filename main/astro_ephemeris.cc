#include "astro_ephemeris.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

namespace astro {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDeg2Rad = kPi / 180.0;
constexpr double kRad2Deg = 180.0 / kPi;

const char* const kSigns[12] = {
    "白羊", "金牛", "双子", "巨蟹", "狮子", "处女",
    "天秤", "天蝎", "射手", "摩羯", "水瓶", "双鱼"
};

struct Elem {
    double a0, da, e0, de, I0, dI, L0, dL, wbar0, dwbar, O0, dO;
};

// JPL Standish (1800-2050) Keplerian elements at J2000
constexpr Elem kElemEarth   = {1.00000261, 0.00000562, 0.01671123, -0.00004392, -0.00001531, -0.01294668, 100.46457166, 35999.37244981, 102.93768193, 0.32327364, 0.0, 0.0};
constexpr Elem kElemMercury = {0.38709927, 0.00000037, 0.20563593,  0.00001906,  7.00497902, -0.00594749, 252.25032350, 149472.67411175, 77.45779628, 0.16047689, 48.33076593, -0.12534081};
constexpr Elem kElemVenus   = {0.72333566, 0.00000390, 0.00677672, -0.00004107,  3.39467605, -0.00078890, 181.97909950, 58517.81538729, 131.60246718, 0.00268329, 76.67984255, -0.27769418};
constexpr Elem kElemMars    = {1.52371034, 0.00001847, 0.09339410,  0.00007882,  1.84969142, -0.00813131,  -4.55343205, 19140.30268499, -23.94362959, 0.44441088, 49.55953891, -0.29257343};
constexpr Elem kElemJupiter = {5.20288700, -0.00011607, 0.04838624, -0.00013253, 1.30439695, -0.00183714,  34.39644051,  3034.74612775,  14.72847983, 0.21252668, 100.47390909, 0.20469106};
constexpr Elem kElemSaturn  = {9.53667594, -0.00125060, 0.05386179, -0.00050991, 2.48599187,  0.00193609,  49.95424423,  1222.49362201,  92.59887831, -0.41897216, 113.66242448, -0.28867794};
constexpr Elem kElemUranus  = {19.18916464, -0.00196176, 0.04725744, -0.00004397, 0.77263783, -0.00242939, 313.23810451,  428.48202785, 170.95427630, 0.40805281, 74.01692503, 0.04240589};
constexpr Elem kElemNeptune = {30.06992276,  0.00026291, 0.00859048,  0.00005105, 1.77004347,  0.00035372, -55.12002969,  218.45945325,  44.96476227, -0.32241464, 131.78422574, -0.00508664};
constexpr Elem kElemPluto   = {39.48211675, -0.00031596, 0.24882730,  0.00005170, 17.14001206, 0.00004818, 238.92903833,  145.20780515, 224.06891629, -0.04062942, 110.30393684, -0.01183482};

enum PlanetId {
    kSun = 0, kMoon, kMercury, kVenus, kMars,
    kJupiter, kSaturn, kUranus, kNeptune, kPluto, kNode, kPlanetCount
};

const char* const kPlanetShort[kPlanetCount] = {
    "日", "月", "水", "金", "火", "木", "土", "天", "海", "冥", "北交"
};

struct NatalPoint {
    const char* name;
    double lon;  // 0..360 回归黄道度数
};

// 用户本命盘核心点位（1996-08-21 14:52 杭州 Placidus）
constexpr NatalPoint kNatalPoints[] = {
    {"本命日(狮子28°/8宫)", 148.50},
    {"本命月(天蝎18°/11宫)", 227.80},
    {"本命水(处女26°/9宫)", 175.82},
    {"本命金(巨蟹13°/7宫)", 102.75},
    {"本命火(巨蟹18°/7宫)", 107.53},
    {"本命木(摩羯8°/1宫)",  278.10},
    {"本命土(白羊6°/3宫)",    6.48},
    {"本命Asc(射手28°)",    268.17},
    {"本命MC(天秤14°)",     194.13},
};

struct AspectDef {
    const char* name;
    double angle;
};

constexpr AspectDef kAspects[] = {
    {"合", 0.0},
    {"六合", 60.0},
    {"刑", 90.0},
    {"拱", 120.0},
    {"冲", 180.0},
};

double Norm360(double deg) {
    double r = std::fmod(deg, 360.0);
    return r < 0.0 ? r + 360.0 : r;
}

double AngleDiff(double a, double b) {
    double d = std::fmod(a - b + 540.0, 360.0) - 180.0;
    return d;
}

int SignIndex(double lon) {
    return static_cast<int>(Norm360(lon) / 30.0) % 12;
}

std::string FormatShortDeg(double lon) {
    double n = Norm360(lon);
    int s = static_cast<int>(n / 30.0) % 12;
    int d = static_cast<int>(std::round(n - s * 30.0));
    if (d >= 30) {
        d = 0;
        s = (s + 1) % 12;
    }
    return std::string(kSigns[s]) + std::to_string(d) + "°";
}

double JulianDayUtc(int y, int m, int d, double hour_utc) {
    if (m <= 2) {
        y -= 1;
        m += 12;
    }
    int A = y / 100;
    int B = 2 - A + (A / 4);
    return std::floor(365.25 * (y + 4716)) + std::floor(30.6001 * (m + 1)) +
           d + hour_utc / 24.0 + B - 1524.5;
}

void HelioXYZ(const Elem& el, double T, double& x, double& y, double& z) {
    double a = el.a0 + el.da * T;
    double e = el.e0 + el.de * T;
    double I = (el.I0 + el.dI * T) * kDeg2Rad;
    double L = el.L0 + el.dL * T;
    double wbar = el.wbar0 + el.dwbar * T;
    double O = el.O0 + el.dO * T;
    double w = (wbar - O) * kDeg2Rad;
    double Orad = O * kDeg2Rad;
    double Mdeg = AngleDiff(L, wbar);
    double M = Mdeg * kDeg2Rad;

    double E = M + e * std::sin(M);
    for (int i = 0; i < 8; ++i) {
        double dE = (M - (E - e * std::sin(E))) / (1.0 - e * std::cos(E));
        E += dE;
        if (std::fabs(dE) < 1e-11) break;
    }

    double xp = a * (std::cos(E) - e);
    double yp = a * std::sqrt(1.0 - e * e) * std::sin(E);
    double cO = std::cos(Orad), sO = std::sin(Orad);
    double cw = std::cos(w), sw = std::sin(w);
    double cI = std::cos(I), sI = std::sin(I);

    x = (cw * cO - sw * sO * cI) * xp + (-sw * cO - cw * sO * cI) * yp;
    y = (cw * sO + sw * cO * cI) * xp + (-sw * sO + cw * cO * cI) * yp;
    z = (sw * sI) * xp + (cw * sI) * yp;
}

double MoonLongitude(double T) {
    double T2 = T * T;
    double T3 = T2 * T;
    double T4 = T3 * T;
    double Lp = Norm360(218.3164477 + 481267.88123421 * T - 0.0015786 * T2 + T3 / 538841.0 - T4 / 65194000.0);
    double D  = Norm360(297.8501921 + 445267.1114034 * T - 0.0018819 * T2 + T3 / 545868.0 - T4 / 113065000.0);
    double M  = Norm360(357.5291092 + 35999.0502909 * T - 0.0001536 * T2 + T3 / 24490000.0);
    double Mp = Norm360(134.9633964 + 477198.8675055 * T + 0.0087414 * T2 + T3 / 69699.0 - T4 / 14712000.0);
    double F  = Norm360(93.2720950  + 483202.0175233 * T - 0.0036539 * T2 - T3 / 3526000.0 + T4 / 863310000.0);
    double A1 = Norm360(119.75 + 131.849 * T);
    double A2 = Norm360(53.09 + 479264.290 * T);
    double E  = 1.0 - 0.002516 * T - 0.0000074 * T2;

    struct Term { int d, m, mp, f; int coef; };
    static constexpr Term kTerms[] = {
        {0,0,1,0, 6288774}, {2,0,-1,0, 1274027}, {2,0,0,0, 658314}, {0,0,2,0, 213618},
        {0,1,0,0, -185116}, {0,0,0,2, -114332}, {2,0,-2,0, 58793}, {2,-1,-1,0, 57066},
        {2,0,1,0, 53322}, {2,-1,0,0, 45758}, {0,1,-1,0, -40923}, {1,0,0,0, -34720},
        {0,1,1,0, -30383}, {2,0,0,-2, 15327}, {0,0,1,2, -12528}, {0,0,1,-2, 10980},
        {4,0,-1,0, 10675}, {0,0,3,0, 10034}, {4,0,-2,0, 8548}, {2,1,-1,0, -7888},
        {2,1,0,0, -6766}, {1,0,-1,0, -5163}, {1,1,0,0, 4987}, {2,-1,1,0, 4036},
        {2,0,2,0, 3994}, {4,0,0,0, 3861}, {2,0,-3,0, 3665}, {0,1,-2,0, -2689},
        {2,0,-1,2, -2602}, {2,-1,-2,0, 2390}, {1,0,1,0, -2348}, {2,-2,0,0, 2236},
        {0,1,2,0, -2120}, {0,2,0,0, -2069}, {2,-2,-1,0, 2048}, {2,0,1,-2, -1773}
    };

    double sl = 0.0;
    for (const auto& t : kTerms) {
        double arg = (t.d * D + t.m * M + t.mp * Mp + t.f * F) * kDeg2Rad;
        double fac = 1.0;
        if (t.m == 1 || t.m == -1) fac = E;
        else if (t.m == 2 || t.m == -2) fac = E * E;
        sl += static_cast<double>(t.coef) * fac * std::sin(arg);
    }
    sl += 3958.0 * std::sin(A1 * kDeg2Rad) +
          1962.0 * std::sin((Lp - F) * kDeg2Rad) +
          318.0 * std::sin(A2 * kDeg2Rad);
    return Norm360(Lp + sl / 1000000.0);
}

void ComputePositionsJD(double jd_utc, double out_lon[kPlanetCount]) {
    double T = (jd_utc + 69.2 / 86400.0 - 2451545.0) / 36525.0;
    double prec = (5029.0966 * T + 1.11113 * T * T) / 3600.0;
    double xe, ye, ze;
    HelioXYZ(kElemEarth, T, xe, ye, ze);

    out_lon[kSun] = Norm360(std::atan2(-ye, -xe) * kRad2Deg + prec - 0.00569);
    out_lon[kMoon] = MoonLongitude(T);

    static const Elem* const kElems[8] = {
        &kElemMercury, &kElemVenus, &kElemMars, &kElemJupiter,
        &kElemSaturn, &kElemUranus, &kElemNeptune, &kElemPluto
    };
    for (int i = 0; i < 8; ++i) {
        double xp, yp, zp;
        HelioXYZ(*kElems[i], T, xp, yp, zp);
        out_lon[kMercury + i] = Norm360(std::atan2(yp - ye, xp - xe) * kRad2Deg + prec);
    }
    out_lon[kNode] = Norm360(125.0445479 - 1934.1362891 * T + 0.0020754 * T * T + (T * T * T) / 467441.0);
}

bool GetCurrentBeijingDate(int& y, int& m, int& d) {
    std::time_t now = std::time(nullptr);
    if (now < 1700000000) return false;  // 未完成 NTP 对时
    std::time_t bj = now + 8 * 3600;
    struct tm tmbuf;
    gmtime_r(&bj, &tmbuf);
    y = tmbuf.tm_year + 1900;
    m = tmbuf.tm_mon + 1;
    d = tmbuf.tm_mday;
    return true;
}

int DaysInMonth(int y, int m) {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) return 30;
    int days = kDays[m - 1];
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0))) {
        days = 29;
    }
    return days;
}

}  // namespace

std::string GetDailyTransit(const std::string& date_str) {
    int y = 0, m = 0, d = 0;
    if (!date_str.empty()) {
        if (std::sscanf(date_str.c_str(), "%d-%d-%d", &y, &m, &d) != 3 &&
            std::sscanf(date_str.c_str(), "%d/%d/%d", &y, &m, &d) != 3) {
            return "日期格式无效，请使用 YYYY-MM-DD 格式。";
        }
    } else if (!GetCurrentBeijingDate(y, m, d)) {
        return "设备尚未完成网络对时，请告知具体日期（YYYY-MM-DD）。";
    }
    if (y < 1900 || y > 2050 || m < 1 || m > 12 || d < 1 || d > DaysInMonth(y, m)) {
        return "日期超出有效范围（支持 1900-2050 年）。";
    }

    // 北京时间 12:00 = UTC 04:00；00:00 = 前日 UTC 16:00；24:00 = 当日 UTC 16:00
    double jd_noon = JulianDayUtc(y, m, d, 4.0);
    double jd_start = jd_noon - 0.5;
    double jd_end = jd_noon + 0.5;

    double lon[kPlanetCount], lon_next[kPlanetCount], lon_start[kPlanetCount], lon_end[kPlanetCount];
    ComputePositionsJD(jd_noon, lon);
    ComputePositionsJD(jd_noon + 0.5, lon_next);
    ComputePositionsJD(jd_start, lon_start);
    ComputePositionsJD(jd_end, lon_end);

    char header[128];
    std::snprintf(header, sizeof(header), "【%04d-%02d-%02d 北京时间12:00 实时行运星历】\n", y, m, d);
    std::string out = header;

    out += "星位：";
    for (int i = 0; i < kPlanetCount; ++i) {
        if (i > 0) out += " ";
        out += kPlanetShort[i];
        out += FormatShortDeg(lon[i]);
        if (i >= kMercury && i <= kPluto && AngleDiff(lon_next[i], lon[i]) < 0.0) {
            out += "R";
        }
    }
    out += "\n";

    // 当日天象事件（月换座、新满月）
    std::string events;
    int ms0 = SignIndex(lon_start[kMoon]);
    int ms1 = SignIndex(lon_end[kMoon]);
    if (ms0 != ms1) {
        events += std::string("月亮换座(") + kSigns[ms0] + "->" + kSigns[ms1] + ") ";
    }
    double d0 = Norm360(lon_start[kMoon] - lon_start[kSun]);
    double d1 = Norm360(lon_end[kMoon] - lon_end[kSun]);
    if (d0 > 330.0 && d1 < 30.0) {
        events += std::string("新月(") + kSigns[SignIndex(lon_end[kSun])] + ") ";
    } else if (d0 < 180.0 && d1 >= 180.0) {
        events += std::string("满月(") + kSigns[SignIndex(lon_end[kMoon])] + ") ";
    }
    if (!events.empty()) {
        out += "当日天象：" + events + "\n";
    }

    // 自动比对当日行运星体（日/月/水/金/火/木/土）与用户本命盘 3° 内紧相位
    struct Hit {
        double orb;
        std::string text;
    };
    std::vector<Hit> hits;
    for (int p = kSun; p <= kSaturn; ++p) {
        double max_orb = (p == kMoon) ? 3.5 : (p <= kMars ? 2.5 : 2.0);
        for (const auto& np : kNatalPoints) {
            double sep = std::fabs(AngleDiff(lon[p], np.lon));
            for (const auto& asp : kAspects) {
                double orb = std::fabs(sep - asp.angle);
                if (orb <= max_orb) {
                    int orb10 = static_cast<int>(std::round(orb * 10.0));
                    std::string item = std::string("行运") + kPlanetShort[p] + FormatShortDeg(lon[p]) +
                                       " " + asp.name + " " + np.name + "(差" +
                                       std::to_string(orb10 / 10) + "." + std::to_string(orb10 % 10) + "°)";
                    hits.push_back({orb, std::move(item)});
                    break;
                }
            }
        }
    }
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.orb < b.orb; });
    out += "今日触发本命紧相位：";
    if (hits.empty()) {
        out += "无明显紧相位（整体平稳）";
    } else {
        size_t limit = std::min<size_t>(hits.size(), 8);
        for (size_t i = 0; i < limit; ++i) {
            if (i > 0) out += "；";
            out += hits[i].text;
        }
    }
    return out;
}

std::string GetMonthlyTransit(const std::string& ym_str) {
    int y = 0, m = 0, dummy_d = 0;
    if (!ym_str.empty()) {
        if (std::sscanf(ym_str.c_str(), "%d-%d-%d", &y, &m, &dummy_d) < 2 &&
            std::sscanf(ym_str.c_str(), "%d/%d/%d", &y, &m, &dummy_d) < 2) {
            return "月份格式无效，请使用 YYYY-MM 格式。";
        }
    } else if (!GetCurrentBeijingDate(y, m, dummy_d)) {
        return "设备尚未完成网络对时，请告知具体月份（YYYY-MM）。";
    }
    if (y < 1900 || y > 2050 || m < 1 || m > 12) {
        return "月份超出有效范围（支持 1900-2050 年）。";
    }

    int days = DaysInMonth(y, m);
    double p_first[kPlanetCount], p_last[kPlanetCount], p_first_next[kPlanetCount];
    double jd_day1 = JulianDayUtc(y, m, 1, 4.0);
    ComputePositionsJD(jd_day1, p_first);
    ComputePositionsJD(jd_day1 + 0.5, p_first_next);
    ComputePositionsJD(JulianDayUtc(y, m, days, 4.0), p_last);

    char header[128];
    std::snprintf(header, sizeof(header), "【%04d年%02d月 实时月运天象汇总】\n", y, m);
    std::string out = header;

    // 1. 慢行星月度范围
    out += "慢行星：";
    for (int p = kJupiter; p <= kNode; ++p) {
        if (p > kJupiter) out += "；";
        out += kPlanetShort[p];
        out += FormatShortDeg(p_first[p]);
        if (p <= kPluto && AngleDiff(p_first_next[p], p_first[p]) < 0.0) out += "R";
        std::string end_s = FormatShortDeg(p_last[p]);
        if (end_s != FormatShortDeg(p_first[p])) {
            out += "->" + end_s;
        }
    }
    out += "\n";

    // 2. 扫描整月：新满月、行星换座（日/水/金/火/木/土）、逆行/顺行转折（水/金/火/木/土）
    std::string lunations;
    std::string ingresses;
    std::string stations;

    double prev[kPlanetCount];
    bool prev_rx[kPlanetCount] = {};
    ComputePositionsJD(JulianDayUtc(y, m, 1, -8.0), prev);  // 1日00:00北京时间
    double prev_mid[kPlanetCount];
    ComputePositionsJD(JulianDayUtc(y, m, 1, -4.0), prev_mid);
    for (int p = kMercury; p <= kSaturn; ++p) {
        prev_rx[p] = AngleDiff(prev_mid[p], prev[p]) < 0.0;
    }

    for (int d = 1; d <= days; ++d) {
        double cur[kPlanetCount], cur_next[kPlanetCount];
        double jd_end = JulianDayUtc(y, m, d, 16.0);  // 当日24:00北京时间
        ComputePositionsJD(jd_end, cur);
        ComputePositionsJD(jd_end + 0.25, cur_next);

        // 新月/满月
        double e0 = Norm360(prev[kMoon] - prev[kSun]);
        double e1 = Norm360(cur[kMoon] - cur[kSun]);
        if (e0 > 330.0 && e1 < 30.0) {
            lunations += std::to_string(d) + "日新月(" + kSigns[SignIndex(cur[kSun])] + ") ";
        } else if (e0 < 180.0 && e1 >= 180.0) {
            lunations += std::to_string(d) + "日满月(" + kSigns[SignIndex(cur[kMoon])] + ") ";
        }

        // 换座
        static constexpr int kCheckIngress[] = {kSun, kMercury, kVenus, kMars, kJupiter, kSaturn};
        for (int p : kCheckIngress) {
            int s0 = SignIndex(prev[p]);
            int s1 = SignIndex(cur[p]);
            if (s0 != s1) {
                ingresses += std::to_string(d) + "日" + kPlanetShort[p] + "入" + kSigns[s1] + " ";
            }
        }

        // 逆行/顺行
        for (int p = kMercury; p <= kSaturn; ++p) {
            bool rx = AngleDiff(cur_next[p], cur[p]) < 0.0;
            if (rx != prev_rx[p]) {
                stations += std::to_string(d) + "日" + kPlanetShort[p] +
                            (rx ? "开始逆行(" : "恢复顺行(") + FormatShortDeg(cur[p]) + ") ";
                prev_rx[p] = rx;
            }
        }

        for (int p = 0; p < kPlanetCount; ++p) prev[p] = cur[p];
    }

    out += "新满月：" + (lunations.empty() ? "无" : lunations) + "\n";
    out += "重要换座：" + (ingresses.empty() ? "无" : ingresses) + "\n";
    out += "逆行转折：" + (stations.empty() ? "本月无行星逆行/顺行转折" : stations) + "\n";

    // 3. 本月内中/慢行星（金/火/木/土）及太阳在月中(15日)触发本命的重点相位
    double mid[kPlanetCount];
    ComputePositionsJD(JulianDayUtc(y, m, 15, 4.0), mid);
    std::string natal_focus;
    int hit_cnt = 0;
    for (int p : {kVenus, kMars, kJupiter, kSaturn}) {
        double max_orb = (p <= kMars) ? 3.5 : 2.5;
        for (const auto& np : kNatalPoints) {
            double sep = std::fabs(AngleDiff(mid[p], np.lon));
            for (const auto& asp : kAspects) {
                double orb = std::fabs(sep - asp.angle);
                if (orb <= max_orb && hit_cnt < 6) {
                    if (hit_cnt > 0) natal_focus += "；";
                    natal_focus += std::string(kPlanetShort[p]) + "(" + FormatShortDeg(mid[p]) +
                                   ")" + asp.name + np.name;
                    hit_cnt++;
                    break;
                }
            }
        }
    }
    out += "本月重点触发本命：" + (natal_focus.empty() ? "无强烈慢星紧相位，以日常节奏为主" : natal_focus);
    return out;
}

}  // namespace astro
