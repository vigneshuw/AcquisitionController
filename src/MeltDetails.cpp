/** @file MeltDetails.cpp
 *  @brief Operator form validation and atomic-percent composition parsing.
 */
#include "MeltDetails.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <regex>
#include <set>
#include <string_view>
#include <vector>

namespace acquisition {
namespace {
std::string field(const Json &payload, const char *key, std::size_t limit, bool required) {
    if (!required && !payload.contains(key)) return {};
    auto text = payload.at(key).get<std::string>();
    // nlohmann's JSON parser validates UTF-8. Match the browser's UTF-16 maxlength.
    std::size_t units = 0;
    for (unsigned char byte : text) {
        if ((byte & 0xc0) != 0x80) units += byte >= 0xf0 ? 2 : 1;
    }
    if (units > limit || text.find('\0') != std::string::npos)
        throw std::invalid_argument(std::string("Invalid ") + key);
    const auto first = text.find_first_not_of(" \t\n\r\f\v");
    if (first == std::string::npos) {
        if (required) throw std::invalid_argument(std::string("Enter ") + key);
        return {};
    }
    return text.substr(first, text.find_last_not_of(" \t\n\r\f\v") - first + 1);
}

void checkComposition(const std::string &formula) {
    static constexpr std::string_view symbols =
        " H He Li Be B C N O F Ne Na Mg Al Si P S Cl Ar K Ca Sc Ti V Cr Mn Fe Co Ni Cu Zn "
        "Ga Ge As Se Br Kr Rb Sr Y Zr Nb Mo Tc Ru Rh Pd Ag Cd In Sn Sb Te I Xe Cs Ba La Ce Pr Nd "
        "Pm Sm Eu Gd Tb Dy Ho Er Tm Yb Lu Hf Ta W Re Os Ir Pt Au Hg Tl Pb Bi Po At Rn Fr Ra Ac Th "
        "Pa U Np Pu Am Cm Bk Cf Es Fm Md No Lr Rf Db Sg Bh Hs Mt Ds Rg Cn Nh Fl Mc Lv Ts Og ";
    static const std::regex token(R"(([A-Z][a-z]?)([0-9]+)(?:\.([0-9]+))?)");
    if (formula.size() > 512) throw std::invalid_argument("Composition exceeds 512 characters");
    std::set<std::string> seen;
    // Column zero holds whole percentages. Sum decimal digits exactly across elements.
    std::vector<int> columns(1);
    for (auto pos = formula.begin(); pos != formula.end();) {
        std::smatch m;
        if (!std::regex_search(pos, formula.end(), m, token, std::regex_constants::match_continuous))
            throw std::invalid_argument("Invalid composition notation");
        const auto symbol = m[1].str();
        if (symbols.find(" " + symbol + " ") == symbols.npos || !seen.insert(symbol).second)
            throw std::invalid_argument("Unknown or repeated element: " + symbol);
        const auto integer = m[2].str();
        int whole = 0;
        const auto parsed = std::from_chars(integer.data(), integer.data() + integer.size(), whole);
        if (parsed.ec != std::errc{} || whole > 100)
            throw std::invalid_argument("Element percentage exceeds 100");
        const auto fraction = m[3].str();
        if (!whole && fraction.find_first_not_of('0') == fraction.npos)
            throw std::invalid_argument("Each percentage must be positive");
        columns[0] += whole;
        columns.resize(std::max(columns.size(), 1 + fraction.size()));
        for (std::size_t i = 0; i < fraction.size(); ++i) columns[i+1] += fraction[i] - '0';
        pos = m[0].second;
    }
    for (auto i = columns.size() - 1; i > 0; --i) {
        if (columns[i] % 10) throw std::invalid_argument("Composition must total exactly 100 at.%");
        columns[i-1] += columns[i] / 10;
    }
    if (columns[0] != 100) throw std::invalid_argument("Composition must total exactly 100 at.%");
}
}
Json validateMeltDetails(const Json &payload) {
    auto composition = field(payload, "composition", 512, true);
    checkComposition(composition);
    const auto &mass = payload.at("total_mass_g");
    const auto &count = payload.at("melt_count");
    if (!mass.is_number() || !std::isfinite(mass.get<double>()) || mass <= 0)
        throw std::invalid_argument("Enter a positive mass in grams");
    if (!count.is_number_integer() || count < 1 || count > 9007199254740991LL)
        throw std::invalid_argument("Enter a positive whole melt count");
    return {{"composition", composition}, {"total_mass_g", mass}, {"melt_count", count},
            {"operator_name", field(payload, "operator_name", 100, true)},
            {"previous_melt_history", field(payload, "previous_melt_history", 4000, false)},
            {"additional_information", field(payload, "additional_information", 4000, false)}};
}
}
