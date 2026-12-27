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

struct CityCoord {
    const char* name;
    double lat;
    double lon;
};

// 覆盖全国主要省会/地级市及常见海外城市（仅占 Flash，不占运行内存）
constexpr CityCoord kCities[] = {
    {"北京", 39.9042, 116.4074}, {"上海", 31.2304, 121.4737},
    {"杭州", 30.2741, 120.1551}, {"广州", 23.1291, 113.2644},
    {"深圳", 22.5431, 114.0579}, {"成都", 30.5728, 104.0668},
    {"重庆", 29.5630, 106.5516}, {"武汉", 30.5928, 114.3055},
    {"南京", 32.0603, 118.7969}, {"西安", 34.3416, 108.9398},
    {"苏州", 31.2989, 120.5853}, {"天津", 39.0842, 117.2010},
    {"长沙", 28.2282, 112.9388}, {"郑州", 34.7466, 113.6253},
    {"青岛", 36.0671, 120.3826}, {"厦门", 24.4798, 118.0894},
    {"宁波", 29.8683, 121.5440}, {"温州", 28.0006, 120.6721},
    {"嘉兴", 30.7461, 120.7555}, {"绍兴", 30.0024, 120.5821},
    {"金华", 29.0791, 119.6474}, {"台州", 28.6564, 121.4208},
    {"湖州", 30.8943, 120.0868}, {"衢州", 28.9358, 118.8744},
    {"丽水", 28.4676, 119.9229}, {"舟山", 29.9855, 122.2072},
    {"无锡", 31.4912, 120.3119}, {"常州", 31.8107, 119.9737},
    {"南通", 31.9802, 120.8943}, {"扬州", 32.3942, 119.4129},
    {"徐州", 34.2044, 117.2859}, {"镇江", 32.1878, 119.4258},
    {"盐城", 33.3474, 120.1636}, {"泰州", 32.4558, 119.9231},
    {"佛山", 23.0215, 113.1214}, {"东莞", 23.0207, 113.7518},
    {"珠海", 22.2710, 113.5767}, {"惠州", 23.1118, 114.4162},
    {"中山", 22.5176, 113.3928}, {"江门", 22.5787, 113.0819},
    {"汕头", 23.3541, 116.6820}, {"湛江", 21.2707, 110.3594},
    {"合肥", 31.8206, 117.2272}, {"芜湖", 31.3529, 118.4331},
    {"福州", 26.0745, 119.2965}, {"泉州", 24.8741, 118.6757},
    {"漳州", 24.5130, 117.6471}, {"济南", 36.6512, 117.1201},
    {"烟台", 37.4638, 121.4479}, {"潍坊", 36.7069, 119.1618},
    {"威海", 37.5131, 122.1204}, {"济宁", 35.4149, 116.5871},
    {"临沂", 35.1047, 118.3564}, {"沈阳", 41.8057, 123.4315},
    {"大连", 38.9140, 121.6147}, {"鞍山", 41.1085, 122.9946},
    {"哈尔滨", 45.8038, 126.5350}, {"大庆", 46.5893, 125.1038},
    {"齐齐哈尔", 47.3543, 123.9182}, {"长春", 43.8171, 125.3235},
    {"吉林", 43.8379, 126.5496}, {"昆明", 25.0389, 102.7183},
    {"贵阳", 26.6470, 106.6302}, {"南宁", 22.8170, 108.3665},
    {"桂林", 25.2736, 110.2900}, {"柳州", 24.3255, 109.4159},
    {"海口", 20.0440, 110.1999}, {"三亚", 18.2528, 109.5119},
    {"石家庄", 38.0428, 114.5149}, {"唐山", 39.6309, 118.1802},
    {"保定", 38.8739, 115.4648}, {"廊坊", 39.5380, 116.6838},
    {"邯郸", 36.6256, 114.5390}, {"秦皇岛", 39.9354, 119.6005},
    {"太原", 37.8706, 112.5489}, {"大同", 40.0768, 113.3001},
    {"南昌", 28.6820, 115.8579}, {"赣州", 25.8318, 114.9350},
    {"九江", 29.7051, 116.0019}, {"洛阳", 34.6197, 112.4540},
    {"宜昌", 30.6920, 111.2865}, {"襄阳", 32.0090, 112.1224},
    {"株洲", 27.8274, 113.1338}, {"岳阳", 29.3571, 113.1289},
    {"绵阳", 31.4675, 104.6791}, {"兰州", 36.0611, 103.8343},
    {"乌鲁木齐", 43.8256, 87.6168}, {"拉萨", 29.6500, 91.1000},
    {"呼和浩特", 40.8414, 111.7519}, {"包头", 40.6574, 109.8404},
    {"银川", 38.4872, 106.2309}, {"西宁", 36.6171, 101.7782},
    {"香港", 22.3193, 114.1694}, {"澳门", 22.1987, 113.5439},
    {"台北", 25.0330, 121.5654}, {"高雄", 22.6273, 120.3014},
    {"东京", 35.6762, 139.6503}, {"大阪", 34.6937, 135.5023},
    {"首尔", 37.5665, 126.9780}, {"新加坡", 1.3521, 103.8198},
    {"曼谷", 13.7563, 100.5018}, {"吉隆坡", 3.1390, 101.6869},
    {"伦敦", 51.5074, -0.1278}, {"巴黎", 48.8566, 2.3522},
    {"纽约", 40.7128, -74.0060}, {"洛杉矶", 34.0522, -118.2437},
    {"旧金山", 37.7749, -122.4194}, {"温哥华", 49.2827, -123.1207},
    {"多伦多", 43.6532, -79.3832}, {"悉尼", -33.8688, 151.2093},
    {"墨尔本", -37.8136, 144.9631}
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

struct NatalPoint {
    std::string name;
    double lon;
};

double Norm360(double deg) {
    double r = std::fmod(deg, 360.0);
    return r < 0.0 ? r + 360.0 : r;
}

double AngleDiff(double a, double b) {
    return std::fmod(a - b + 540.0, 360.0) - 180.0;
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

std::string FormatDegMin(double lon) {
    double n = Norm360(lon);
    int s = static_cast<int>(n / 30.0) % 12;
    double rem = n - s * 30.0;
    int d = static_cast<int>(rem);
    int m = static_cast<int>(std::round((rem - d) * 60.0));
    if (m >= 60) {
        m = 0;
        d += 1;
        if (d >= 30) {
            d = 0;
            s = (s + 1) % 12;
        }
    }
    std::string ms = (m < 10 ? "0" : "") + std::to_string(m);
    return std::string(kSigns[s]) + std::to_string(d) + "°" + ms + "'";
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
    double M = AngleDiff(L, wbar) * kDeg2Rad;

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
    double dt_sec = (jd_utc >= 2458849.5) ? 69.2 : 62.0;
    double T = (jd_utc + dt_sec / 86400.0 - 2451545.0) / 36525.0;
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

// 计算上升点 Asc 与天顶 MC（基于格林威治平恒星时 GMST + 黄赤交角）
void ComputeAscMc(double jd_utc, double lat_deg, double lon_deg, double& out_asc, double& out_mc) {
    double T = (jd_utc - 2451545.0) / 36525.0;
    double gmst = Norm360(280.46061837 + 360.98564736629 * (jd_utc - 2451545.0) +
                          0.000387933 * T * T - (T * T * T) / 38710000.0);
    double lst = Norm360(gmst + lon_deg) * kDeg2Rad;
    double eps = (23.4392911 - 0.013004167 * T) * kDeg2Rad;
    double phi = lat_deg * kDeg2Rad;

    out_mc = Norm360(std::atan2(std::sin(lst), std::cos(lst) * std::cos(eps)) * kRad2Deg);
    out_asc = Norm360(std::atan2(std::cos(lst),
                                 -(std::sin(lst) * std::cos(eps) + std::tan(phi) * std::sin(eps))) * kRad2Deg);
}

bool ParseBirthDateTime(const std::string& s, int& y, int& m, int& d, int& hh, int& mm, bool& has_time) {
    y = m = d = 0;
    hh = 12;
    mm = 0;
    has_time = false;
    if (s.empty()) return false;

    int n = std::sscanf(s.c_str(), "%d-%d-%d %d:%d", &y, &m, &d, &hh, &mm);
    if (n < 3) n = std::sscanf(s.c_str(), "%d-%d-%dT%d:%d", &y, &m, &d, &hh, &mm);
    if (n < 3) n = std::sscanf(s.c_str(), "%d/%d/%d %d:%d", &y, &m, &d, &hh, &mm);
    if (n < 3) return false;

    if (y < 1900 || y > 2050 || m < 1 || m > 12 || d < 1 || d > DaysInMonth(y, m)) {
        return false;
    }
    if (n >= 4) {
        if (hh < 0 || hh > 23) return false;
        if (n == 4) mm = 0;
        if (mm < 0 || mm > 59) return false;
        has_time = true;
    }
    return true;
}

struct ComputedNatal {
    bool valid = false;
    bool has_time = false;
    bool has_angles = false;
    double lon[kPlanetCount] = {};
    bool rx[kPlanetCount] = {};
    double asc = 0.0;
    double mc = 0.0;
    std::vector<NatalPoint> points;
    std::string label;
};

ComputedNatal ComputeNatal(const BirthProfile& profile) {
    ComputedNatal res;
    int y = 0, m = 0, d = 0, hh = 12, mm = 0;
    if (!ParseBirthDateTime(profile.birth_dt, y, m, d, hh, mm, res.has_time)) {
        return res;
    }
    res.valid = true;

    double hour_utc = static_cast<double>(hh) + static_cast<double>(mm) / 60.0 - 8.0;
    double jd_utc = JulianDayUtc(y, m, d, hour_utc);
    double lon_next[kPlanetCount];
    ComputePositionsJD(jd_utc, res.lon);
    ComputePositionsJD(jd_utc + 0.5, lon_next);
    for (int i = kMercury; i <= kPluto; ++i) {
        res.rx[i] = AngleDiff(lon_next[i], res.lon[i]) < 0.0;
    }

    double lat = profile.lat;
    double lon = profile.lon;
    if ((lat > 90.0 || lon > 180.0) && !profile.city.empty()) {
        LookupCityCoords(profile.city, lat, lon);
    }
    if (res.has_time && lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0) {
        ComputeAscMc(jd_utc, lat, lon, res.asc, res.mc);
        res.has_angles = true;
    }

    for (int p = kSun; p <= kSaturn; ++p) {
        if (p == kMoon && !res.has_time) continue;
        std::string pname = std::string("本命") + kPlanetShort[p] + "(" + FormatShortDeg(res.lon[p]) + ")";
        res.points.push_back({pname, res.lon[p]});
    }
    if (res.has_angles) {
        res.points.push_back({"本命Asc(" + FormatShortDeg(res.asc) + ")", res.asc});
        res.points.push_back({"本命MC(" + FormatShortDeg(res.mc) + ")", res.mc});
    }

    char buf[64];
    if (res.has_time) {
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d", y, m, d, hh, mm);
    } else {
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d(无时刻)", y, m, d);
    }
    res.label = buf;
    if (!profile.city.empty()) {
        res.label += " " + profile.city;
    }
    return res;
}

bool GetCurrentBeijingDateOffset(int day_offset, int& y, int& m, int& d) {
    std::time_t now = std::time(nullptr);
    if (now < 1700000000) return false;
    std::time_t bj = now + 8 * 3600 + static_cast<std::time_t>(day_offset) * 86400;
    struct tm tmbuf;
    gmtime_r(&bj, &tmbuf);
    y = tmbuf.tm_year + 1900;
    m = tmbuf.tm_mon + 1;
    d = tmbuf.tm_mday;
    return true;
}

}  // namespace

bool LookupCityCoords(const std::string& city, double& out_lat, double& out_lon) {
    if (city.empty()) return false;
    for (const auto& c : kCities) {
        if (city.find(c.name) != std::string::npos) {
            out_lat = c.lat;
            out_lon = c.lon;
            return true;
        }
    }
    return false;
}

bool ValidateBirthDateTime(const std::string& birth_dt) {
    int y, m, d, hh, mm;
    bool has_time;
    return ParseBirthDateTime(birth_dt, y, m, d, hh, mm, has_time);
}

std::string GetNatalSummary(const BirthProfile& profile) {
    ComputedNatal natal = ComputeNatal(profile);
    if (!natal.valid) {
        return "出生日期格式无效，请使用 YYYY-MM-DD 或 YYYY-MM-DD HH:MM（北京时间）。";
    }
    std::string out = "【本命星盘 " + natal.label + "】\n";
    if (natal.has_angles) {
        out += "四轴：上升Asc " + FormatDegMin(natal.asc) + "；天顶MC " + FormatDegMin(natal.mc) + "\n";
    } else if (!natal.has_time) {
        out += "提示：未提供精确出生时刻，不含上升/天顶，月亮按中午12:00估算（误差约±6°）。\n";
    } else {
        out += "提示：未匹配到出生地经纬度，不含上升/天顶，十大行星位置精确。\n";
    }
    out += "星位：";
    for (int i = 0; i < kPlanetCount; ++i) {
        if (i > 0) out += " ";
        out += kPlanetShort[i];
        out += FormatDegMin(natal.lon[i]);
        if (natal.rx[i]) out += "R";
    }
    return out;
}

std::string GetDailyTransit(const std::string& date_str, const BirthProfile& profile) {
    int y = 0, m = 0, d = 0;
    if (date_str.empty() || date_str == "today" || date_str == "今天") {
        if (!GetCurrentBeijingDateOffset(0, y, m, d)) {
            return "设备尚未完成网络对时，请告知具体日期（YYYY-MM-DD）。";
        }
    } else if (date_str == "tomorrow" || date_str == "明天") {
        if (!GetCurrentBeijingDateOffset(1, y, m, d)) {
            return "设备尚未完成网络对时，请告知具体日期（YYYY-MM-DD）。";
        }
    } else if (date_str == "yesterday" || date_str == "昨天") {
        if (!GetCurrentBeijingDateOffset(-1, y, m, d)) {
            return "设备尚未完成网络对时，请告知具体日期（YYYY-MM-DD）。";
        }
    } else if (std::sscanf(date_str.c_str(), "%d-%d-%d", &y, &m, &d) != 3 &&
               std::sscanf(date_str.c_str(), "%d/%d/%d", &y, &m, &d) != 3) {
        return "日期格式无效，请使用 YYYY-MM-DD 格式。";
    }

    if (y < 1900 || y > 2050 || m < 1 || m > 12 || d < 1 || d > DaysInMonth(y, m)) {
        return "日期超出有效范围（支持 1900-2050 年）。";
    }

    // 北京时间 12:00 = UTC 04:00；00:00 = jd_noon - 0.5；24:00 = jd_noon + 0.5
    double jd_noon = JulianDayUtc(y, m, d, 4.0);
    double lon[kPlanetCount], lon_start[kPlanetCount], lon_end[kPlanetCount];
    ComputePositionsJD(jd_noon, lon);
    ComputePositionsJD(jd_noon - 0.5, lon_start);
    ComputePositionsJD(jd_noon + 0.5, lon_end);

    bool is_rx[kPlanetCount] = {};
    for (int i = kMercury; i <= kPluto; ++i) {
        is_rx[i] = AngleDiff(lon_end[i], lon[i]) < 0.0;
    }

    char header[128];
    std::snprintf(header, sizeof(header), "【%04d-%02d-%02d 北京时间12:00 实时行运星历】\n", y, m, d);
    std::string out = header;

    out += "星位：";
    for (int i = 0; i < kPlanetCount; ++i) {
        if (i > 0) out += " ";
        out += kPlanetShort[i];
        out += FormatShortDeg(lon[i]);
        if (is_rx[i]) out += "R";
    }
    out += "\n";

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

    ComputedNatal natal = ComputeNatal(profile);
    if (natal.valid) {
        out += "对照本命(" + natal.label;
        if (natal.has_angles) {
            out += " Asc" + FormatShortDeg(natal.asc) + " MC" + FormatShortDeg(natal.mc);
        }
        out += ")今日紧相位：";

        struct Hit {
            double orb;
            std::string text;
        };
        std::vector<Hit> hits;
        // 包含全部十大行星（外行星天/海/冥采用1.5°紧容许度）
        for (int p = kSun; p <= kPluto; ++p) {
            double max_orb = (p == kMoon) ? 3.5 : (p <= kMars ? 2.5 : (p <= kSaturn ? 2.0 : 1.5));
            for (const auto& np : natal.points) {
                double sep = std::fabs(AngleDiff(lon[p], np.lon));
                for (const auto& asp : kAspects) {
                    double orb = std::fabs(sep - asp.angle);
                    if (orb <= max_orb) {
                        int orb10 = static_cast<int>(std::round(orb * 10.0));
                        std::string item = std::string("行运") + kPlanetShort[p] + FormatShortDeg(lon[p]) +
                                           (is_rx[p] ? "R" : "") + " " + asp.name + " " + np.name +
                                           "(差" + std::to_string(orb10 / 10) + "." + std::to_string(orb10 % 10) + "°)";
                        hits.push_back({orb, std::move(item)});
                        break;
                    }
                }
            }
        }
        std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.orb < b.orb; });
        if (hits.empty()) {
            out += "无明显紧相位（整体平稳）";
        } else {
            size_t limit = std::min<size_t>(hits.size(), 8);
            for (size_t i = 0; i < limit; ++i) {
                if (i > 0) out += "；";
                out += hits[i].text;
            }
        }
    }
    return out;
}

std::string GetMonthlyTransit(const std::string& ym_str, const BirthProfile& profile) {
    int y = 0, m = 0, dummy_d = 0;
    if (ym_str.empty() || ym_str == "this_month" || ym_str == "本月") {
        if (!GetCurrentBeijingDateOffset(0, y, m, dummy_d)) {
            return "设备尚未完成网络对时，请告知具体月份（YYYY-MM）。";
        }
    } else if (ym_str == "next_month" || ym_str == "下个月" || ym_str == "下月") {
        if (!GetCurrentBeijingDateOffset(0, y, m, dummy_d)) {
            return "设备尚未完成网络对时，请告知具体月份（YYYY-MM）。";
        }
        if (++m > 12) {
            m = 1;
            ++y;
        }
    } else if (std::sscanf(ym_str.c_str(), "%d-%d-%d", &y, &m, &dummy_d) < 2 &&
               std::sscanf(ym_str.c_str(), "%d/%d/%d", &y, &m, &dummy_d) < 2) {
        return "月份格式无效，请使用 YYYY-MM 格式。";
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

    std::string lunations;
    std::string ingresses;
    std::string stations;

    double prev[kPlanetCount], prev_mid[kPlanetCount];
    bool prev_rx[kPlanetCount] = {};
    ComputePositionsJD(JulianDayUtc(y, m, 1, -8.0), prev);
    ComputePositionsJD(JulianDayUtc(y, m, 1, -4.0), prev_mid);
    for (int p = kMercury; p <= kSaturn; ++p) {
        prev_rx[p] = AngleDiff(prev_mid[p], prev[p]) < 0.0;
    }

    for (int d = 1; d <= days; ++d) {
        double cur[kPlanetCount], cur_next[kPlanetCount];
        double jd_end = JulianDayUtc(y, m, d, 16.0);
        ComputePositionsJD(jd_end, cur);
        ComputePositionsJD(jd_end + 0.25, cur_next);

        double e0 = Norm360(prev[kMoon] - prev[kSun]);
        double e1 = Norm360(cur[kMoon] - cur[kSun]);
        if (e0 > 330.0 && e1 < 30.0) {
            lunations += std::to_string(d) + "日新月(" + kSigns[SignIndex(cur[kSun])] + ") ";
        } else if (e0 < 180.0 && e1 >= 180.0) {
            lunations += std::to_string(d) + "日满月(" + kSigns[SignIndex(cur[kMoon])] + ") ";
        }

        static constexpr int kCheckIngress[] = {kSun, kMercury, kVenus, kMars, kJupiter, kSaturn};
        for (int p : kCheckIngress) {
            int s0 = SignIndex(prev[p]);
            int s1 = SignIndex(cur[p]);
            if (s0 != s1) {
                ingresses += std::to_string(d) + "日" + kPlanetShort[p] + "入" + kSigns[s1] + " ";
            }
        }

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
    out += "逆行转折：" + (stations.empty() ? "本月无行星逆行/顺行转折" : stations);

    ComputedNatal natal = ComputeNatal(profile);
    if (natal.valid) {
        double mid[kPlanetCount];
        ComputePositionsJD(JulianDayUtc(y, m, 15, 4.0), mid);
        std::string natal_focus;
        int hit_cnt = 0;
        for (int p : {kVenus, kMars, kJupiter, kSaturn, kUranus, kNeptune, kPluto}) {
            double max_orb = (p <= kMars) ? 3.5 : (p <= kSaturn ? 2.5 : 1.8);
            for (const auto& np : natal.points) {
                double sep = std::fabs(AngleDiff(mid[p], np.lon));
                for (const auto& asp : kAspects) {
                    double orb = std::fabs(sep - asp.angle);
                    if (orb <= max_orb && hit_cnt < 8) {
                        if (hit_cnt > 0) natal_focus += "；";
                        natal_focus += std::string(kPlanetShort[p]) + "(" + FormatShortDeg(mid[p]) +
                                       ")" + asp.name + np.name;
                        hit_cnt++;
                        break;
                    }
                }
            }
        }
        out += "\n对照本命(" + natal.label + ")本月重点触发：" +
               (natal_focus.empty() ? "无强烈慢星紧相位，以日常节奏为主" : natal_focus);
    }
    return out;
}

}  // namespace astro
