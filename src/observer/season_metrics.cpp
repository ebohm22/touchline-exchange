#include "exchange/observer/season_metrics.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>

#include "exchange/observer/projections.hpp"

namespace exchange::observer {

std::string archetype_of(const std::string& account_name) {
    const auto underscore = account_name.find_last_of('_');
    if (underscore == std::string::npos || underscore + 1 >= account_name.size()) return account_name;
    for (std::size_t i = underscore + 1; i < account_name.size(); ++i) {
        if (std::isdigit(static_cast<unsigned char>(account_name[i])) == 0) return account_name;
    }
    return account_name.substr(0, underscore);
}

namespace {

// The per-club open/last price and cumulative performance, in one pass.
struct ClubState {
    exchange::Price open = 0;
    exchange::Price last = 0;
    double performance = 0.0;
};

double pearson(const std::vector<double>& xs, const std::vector<double>& ys) {
    const std::size_t n = xs.size();
    if (n < 2) return 0.0;
    double mx = 0.0, my = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        mx += xs[i];
        my += ys[i];
    }
    mx /= static_cast<double>(n);
    my /= static_cast<double>(n);
    double cov = 0.0, vx = 0.0, vy = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double dx = xs[i] - mx;
        const double dy = ys[i] - my;
        cov += dx * dy;
        vx += dx * dx;
        vy += dy * dy;
    }
    if (vx <= 0.0 || vy <= 0.0) return 0.0;  // a flat axis has no correlation
    return cov / std::sqrt(vx * vy);
}

}  // namespace

std::vector<ClubReturn> club_returns(const SeasonRecording& recording,
                                     const custody::DividendFormula& formula,
                                     std::uint64_t up_to_sequence) {
    std::map<custody::Symbol, ClubState> clubs;  // ordered -> deterministic output
    recording.visit_up_to(up_to_sequence, [&](const SeasonEvent& event) {
        switch (event.type) {
            case SeasonEventType::Listing: {
                ClubState& c = clubs[event.symbol.value_or("")];
                c.open = event.opening_price.value_or(0);
                c.last = c.open;  // no trade yet -> price is the opening print
                break;
            }
            case SeasonEventType::Trade: {
                auto it = clubs.find(event.symbol.value_or(""));
                if (it != clubs.end()) it->second.last = event.trade_price.value_or(0);
                break;
            }
            case SeasonEventType::MatchResult: {
                const int hg = event.home_score.value_or(0);
                const int ag = event.away_score.value_or(0);
                auto home = clubs.find(event.home_club.value_or(""));
                if (home != clubs.end())
                    home->second.performance += static_cast<double>(custody::dividend_per_share(formula, hg, ag));
                auto away = clubs.find(event.away_club.value_or(""));
                if (away != clubs.end())
                    away->second.performance += static_cast<double>(custody::dividend_per_share(formula, ag, hg));
                break;
            }
            default:
                break;
        }
    });

    std::vector<ClubReturn> out;
    out.reserve(clubs.size());
    for (const auto& [symbol, state] : clubs) {
        ClubReturn row;
        row.symbol = symbol;
        row.open_price = state.open;
        row.last_price = state.last;
        row.price_return = state.open > 0 ? static_cast<double>(state.last - state.open) /
                                                static_cast<double>(state.open)
                                          : 0.0;
        row.performance = state.performance;
        out.push_back(std::move(row));
    }
    return out;
}

MarketBalanceMetrics compute_market_balance(const SeasonRecording& recording,
                                            const custody::DividendFormula& formula,
                                            std::uint64_t up_to_sequence, double stickiness_band) {
    MarketBalanceMetrics m;
    m.stickiness_band = stickiness_band;

    // Breadth + the performance/price correlation, from the per-club rows.
    const std::vector<ClubReturn> clubs = club_returns(recording, formula, up_to_sequence);
    m.clubs = clubs.size();
    std::vector<double> perf, ret;
    perf.reserve(clubs.size());
    ret.reserve(clubs.size());
    for (const ClubReturn& c : clubs) {
        if (c.last_price < c.open_price) ++m.clubs_below_open;
        perf.push_back(c.performance);
        ret.push_back(c.price_return);
    }
    if (m.clubs > 0) m.breadth_below_open = static_cast<double>(m.clubs_below_open) / static_cast<double>(m.clubs);
    m.performance_price_correlation = pearson(perf, ret);

    // Starting cash per account, for the net-worth-return grouping.
    std::map<custody::AccountId, custody::Cents> starting_cash;
    std::map<custody::AccountId, std::string> names;
    recording.visit_up_to(up_to_sequence, [&](const SeasonEvent& event) {
        if (event.type == SeasonEventType::AccountCreated && !event.is_house.value_or(false)) {
            const custody::AccountId id = event.account_id.value_or(custody::NO_ACCOUNT);
            starting_cash[id] = event.starting_cash.value_or(0);
            names[id] = event.account_name.value_or("");
        }
    });

    // Archetype return dispersion, from the leaderboard net worth vs. start.
    std::map<std::string, std::vector<double>> returns_by_archetype;
    for (const LeaderboardRow& row : compute_leaderboard(recording, up_to_sequence)) {
        const auto cash_it = starting_cash.find(row.account_id);
        if (cash_it == starting_cash.end() || cash_it->second == 0) continue;
        const double r = static_cast<double>(row.net_worth) / static_cast<double>(cash_it->second) - 1.0;
        returns_by_archetype[archetype_of(row.name)].push_back(r);
    }
    std::vector<double> all_returns;
    for (const auto& [archetype, rs] : returns_by_archetype) {
        double sum = 0.0;
        for (double r : rs) {
            sum += r;
            all_returns.push_back(r);
        }
        m.archetype_mean_return[archetype] = sum / static_cast<double>(rs.size());
        m.archetype_count[archetype] = rs.size();
    }
    if (!all_returns.empty()) {
        double grand = 0.0;
        for (double r : all_returns) grand += r;
        grand /= static_cast<double>(all_returns.size());
        double within = 0.0, between = 0.0;
        for (const auto& [archetype, rs] : returns_by_archetype) {
            const double mean_g = m.archetype_mean_return[archetype];
            for (double r : rs) within += (r - mean_g) * (r - mean_g);
            between += static_cast<double>(rs.size()) * (mean_g - grand) * (mean_g - grand);
        }
        m.within_group_return_variance = within / static_cast<double>(all_returns.size());
        m.between_group_return_variance = between / static_cast<double>(all_returns.size());
    }

    // Fundamentalist engagement: the fraction of fundamentalist bots holding a
    // non-zero net position (a market with real dispersion always offers a value
    // investor something to own on one side or the other).
    const HoldingsMatrix holdings = compute_holdings(recording, up_to_sequence);
    for (const auto& [id, name] : names) {
        if (archetype_of(name) != "fundamentalist") continue;
        ++m.fundamentalist_bots;
        const auto it = holdings.find(id);
        bool active = false;
        if (it != holdings.end()) {
            for (const auto& [symbol, qty] : it->second) {
                if (qty != 0) {
                    active = true;
                    break;
                }
            }
        }
        if (active) ++m.fundamentalist_active;
    }
    if (m.fundamentalist_bots > 0) {
        m.fundamentalist_engagement =
            static_cast<double>(m.fundamentalist_active) / static_cast<double>(m.fundamentalist_bots);
    }

    // Float utilization + price stickiness, per club.
    std::map<custody::Symbol, custody::Shares> issued;
    recording.visit_up_to(up_to_sequence, [&](const SeasonEvent& event) {
        if (event.type == SeasonEventType::Listing) {
            issued[event.symbol.value_or("")] = event.issued_shares.value_or(0);
        }
    });
    const auto house_it = holdings.find(custody::HOUSE_ACCOUNT);
    double util_sum = 0.0, stick_sum = 0.0;
    std::size_t util_n = 0, stick_n = 0;
    for (const ClubReturn& c : clubs) {
        const auto issued_it = issued.find(c.symbol);
        if (issued_it != issued.end() && issued_it->second > 0) {
            // Float = issued minus what the house still holds (its unsold
            // inventory plus any retired-to-treasury remainder), over issued.
            custody::Shares house = 0;
            if (house_it != holdings.end()) {
                const auto s = house_it->second.find(c.symbol);
                if (s != house_it->second.end()) house = s->second;
            }
            const double util =
                static_cast<double>(issued_it->second - house) / static_cast<double>(issued_it->second);
            m.float_utilization[c.symbol] = util;
            util_sum += util;
            ++util_n;
        }
        const std::vector<PricePoint> hist = compute_price_history(recording, c.symbol, up_to_sequence);
        if (!hist.empty() && c.open_price > 0) {
            const double lo = static_cast<double>(c.open_price) * (1.0 - stickiness_band);
            const double hi = static_cast<double>(c.open_price) * (1.0 + stickiness_band);
            std::size_t in_band = 0;
            for (const PricePoint& p : hist) {
                if (static_cast<double>(p.price) >= lo && static_cast<double>(p.price) <= hi) ++in_band;
            }
            const double stick = static_cast<double>(in_band) / static_cast<double>(hist.size());
            m.price_stickiness[c.symbol] = stick;
            stick_sum += stick;
            ++stick_n;
        }
    }
    if (util_n > 0) m.avg_float_utilization = util_sum / static_cast<double>(util_n);
    if (stick_n > 0) m.avg_price_stickiness = stick_sum / static_cast<double>(stick_n);

    return m;
}

std::string MarketBalanceMetrics::summary() const {
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out.precision(3);
    out << "market balance metrics:\n";
    out << "  breadth (clubs below open): " << clubs_below_open << "/" << clubs << " = "
        << breadth_below_open << "\n";
    out << "  performance-price correlation: " << performance_price_correlation << "\n";
    out << "  fundamentalist engagement: " << fundamentalist_active << "/" << fundamentalist_bots
        << " = " << fundamentalist_engagement << "\n";
    out << "  archetype mean net-worth return:";
    for (const auto& [archetype, mean] : archetype_mean_return) {
        out << " " << archetype << "(" << archetype_count.at(archetype) << ")=" << mean;
    }
    out << "\n";
    out << "  return variance within/between groups: " << within_group_return_variance << " / "
        << between_group_return_variance << "\n";
    out << "  avg float utilization: " << avg_float_utilization << "\n";
    out << "  avg price stickiness (within +/-" << stickiness_band << " of open): " << avg_price_stickiness
        << "\n";
    return out.str();
}

}  // namespace exchange::observer
