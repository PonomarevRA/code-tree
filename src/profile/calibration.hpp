#pragma once
#include "snapshot.hpp"
#include <charconv>
#include <cmath>

namespace ct::profile {
// Estimate the probability that a site has at least one correct candidate.
// Calibration never chooses a winner within an ambiguous target set.
class Calibration {
    struct Bin {
        size_t from=0;
        unsigned yes=0,total=0;
        double rate() const { return (yes+1.0)/(total+2.0); }
    };
    using Rates=std::array<double,10>;
    using Bins=std::array<Bin,10>;
    std::array<Rates,2> byScope{};
    bool scoped=false;

    // Map a validated score, including the right endpoint, into a decile.
    static size_t index(double score) { return std::min<size_t>(9,size_t(score*10)); }

    // Adjacent empirical rates must not decrease with stronger evidence.
    // Pool violations into a single bin, then fill unseen gaps with the
    // preceding rate. Use the nearest observation outside the fitted range.
    static Rates fit(const Bins& bins) {
        std::vector<Bin> groups;
        for (size_t i=0;i<bins.size();++i) {
            if (!bins[i].total) continue;
            Bin merged=bins[i];
            merged.from=i;
            while (!groups.empty() && groups.back().rate()>merged.rate()) {
                auto last=groups.back();
                groups.pop_back();
                merged.from=last.from;
                merged.total+=last.total;
                merged.yes+=last.yes;
            }
            groups.push_back(merged);
        }
        if (groups.empty()) throw std::invalid_argument("empty calibration");
        Rates rates;
        rates.fill(groups.front().rate());
        for (auto& group:groups) std::fill(rates.begin()+group.from,rates.end(),group.rate());
        return rates;
    }

    // Each row is one call site, irrespective of its number of alternatives.
    static void observe(Bin& bin,bool positive) {
        ++bin.total;
        if (positive) ++bin.yes;
    }

    struct Sample {
        size_t slot;
        bool positive,cross;
    };

    // Parse a single strict LF-delimited row. Reject mixed file formats and
    // malformed weights before converting to an unsigned bin number.
    static Sample sample(Text line,bool scoped) {
        bool cross=false;
        if (scoped) {
            cross=line.ends_with(" cross");
            if (!cross && !line.ends_with(" local"))
                throw std::invalid_argument("expected local or cross calibration scope");
            line.remove_suffix(6);
        }
        double score=0;
        auto res=std::from_chars(line.data(),line.data()+line.size(),score);
        auto label=line.substr(size_t(res.ptr-line.data()));
        if (res.ec!=std::errc{} || !std::isfinite(score) || score<0 || score>1 ||
            (label!=" 1" && label!=" 0")) throw std::invalid_argument("bad calibration sample");
        return {index(score),label==" 1",cross};
    }

public:
    // CTCAL2 adds only the location of the candidate set. Cross-file sites
    // can have the same score as local ones despite missing package evidence.
    explicit Calibration(const fs::path& path) {
        Mapping input(path);
        auto data=input.view();
        scoped=data.starts_with("CTCAL2\n");
        if ((!scoped && !data.starts_with("CTCAL1\n")) || data.size()>(4u<<20))
            throw std::invalid_argument("expected CTCAL1 or CTCAL2 calibration");
        data.remove_prefix(7);
        Bins all{};
        std::array<Bins,2> split{};
        std::array<unsigned,2> counts{};
        while (!data.empty()) {
            auto end=data.find('\n');
            auto line=data.substr(0,end);
            auto [slot,positive,cross]=sample(line,scoped);
            observe(all[slot],positive);
            if (scoped) {
                observe(split[cross][slot],positive);
                ++counts[cross];
            }
            if (end==Text::npos) break;
            data.remove_prefix(end+1);
        }
        const auto pooled=fit(all);
        // A tiny or missing stratum must not determine every score in it.
        for (size_t i=0;i<split.size();++i)
            byScope[i]=counts[i]>=4 ? fit(split[i]) : pooled;
    }

    // A local match shadows all cross-file alternatives at the same site.
    double operator()(double score,bool cross) const { return byScope[cross][index(score)]; }
    // Report the chosen format even if one sparse subset used pooled rates.
    const char* model() const { return scoped ? "scope-bins-v2" : "pooled-bins-v1"; }
};
}
