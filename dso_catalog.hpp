#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace astro {

struct DsoObject {
    std::string id;         // e.g. "NGC224", "IC434", "Mel22", "B33"
    std::string messier;    // e.g. "M31" or ""
    std::string common;     // e.g. "Andromeda Galaxy" or ""
    std::string type;       // e.g. "G", "Neb", "OCl", "GCl", "PN", "HII", "SNR", "DrkN"
    std::string constellation;
    double ra_deg = 0.0;    // J2000 RA in degrees [0, 360)
    double dec_deg = 0.0;   // J2000 Dec in degrees [-90, +90]
    float vmag = 99.0f;
    float majax_arcmin = 0.0f;

    // Precomputed normalized search keys (lowercase, spaces/leading zeros normalized).
    std::string key_id;
    std::string key_messier;
    std::string key_common;

    std::string primary_label() const {
        if (!messier.empty()) return messier;
        return id;
    }

    std::string display_name() const {
        std::string s = primary_label();
        if (!messier.empty() && !id.empty() && id != messier) s += " / " + id;
        if (!common.empty()) {
            // Take first common name for compact HUD display
            auto comma = common.find(',');
            std::string first = (comma == std::string::npos) ? common : common.substr(0, comma);
            s += " — " + first;
        }
        return s;
    }

    std::string short_label() const {
        std::string s = primary_label();
        if (!common.empty()) {
            auto comma = common.find(',');
            std::string first = (comma == std::string::npos) ? common : common.substr(0, comma);
            s += " " + first;
        }
        return s;
    }
};

class DsoCatalog {
public:
    static std::string normalize_query(const std::string &raw) {
        std::string lower;
        lower.reserve(raw.size());
        for (unsigned char c : raw) {
            if (std::isalnum(c)) lower.push_back(char(std::tolower(c)));
        }
        // Collapse leading zeros after catalog prefix (e.g. "m031" -> "m31", "ngc0224" -> "ngc224").
        size_t i = 0;
        while (i < lower.size() && std::isalpha(static_cast<unsigned char>(lower[i]))) ++i;
        if (i > 0 && i < lower.size() && std::isdigit(static_cast<unsigned char>(lower[i]))) {
            size_t z = i;
            while (z + 1 < lower.size() && lower[z] == '0' &&
                   std::isdigit(static_cast<unsigned char>(lower[z + 1])))
                ++z;
            if (z > i) lower.erase(i, z - i);
        }
        return lower;
    }

    static std::string to_lower(const std::string &raw) {
        std::string out;
        out.reserve(raw.size());
        for (unsigned char c : raw) out.push_back(char(std::tolower(c)));
        return out;
    }

    bool load(const std::string &path, std::string *err = nullptr) {
        objects_.clear();
        std::ifstream in(path);
        if (!in) {
            if (err) *err = "cannot open DSO catalog: " + path;
            return false;
        }
        std::string line;
        if (!std::getline(in, line)) {
            if (err) *err = "empty DSO catalog: " + path;
            return false;
        }
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            if (line.back() == '\r') line.pop_back();
            std::vector<std::string> cols;
            cols.reserve(9);
            size_t start = 0;
            while (true) {
                size_t tab = line.find('\t', start);
                if (tab == std::string::npos) {
                    cols.push_back(line.substr(start));
                    break;
                }
                cols.push_back(line.substr(start, tab - start));
                start = tab + 1;
            }
            if (cols.size() < 9) continue;
            DsoObject obj;
            obj.id = std::move(cols[0]);
            obj.messier = std::move(cols[1]);
            obj.common = std::move(cols[2]);
            obj.type = std::move(cols[3]);
            obj.constellation = std::move(cols[4]);
            obj.ra_deg = std::atof(cols[5].c_str());
            obj.dec_deg = std::atof(cols[6].c_str());
            obj.vmag = float(std::atof(cols[7].c_str()));
            obj.majax_arcmin = float(std::atof(cols[8].c_str()));
            obj.key_id = normalize_query(obj.id);
            obj.key_messier = normalize_query(obj.messier);
            obj.key_common = to_lower(obj.common);
            objects_.push_back(std::move(obj));
        }
        return !objects_.empty();
    }

    bool loaded() const { return !objects_.empty(); }
    size_t size() const { return objects_.size(); }
    const std::vector<DsoObject> &objects() const { return objects_; }

    // Exact or best ranked lookup (for CLI --target).
    const DsoObject *find_best(const std::string &query) const {
        auto res = search(query, 1);
        return res.empty() ? nullptr : res.front();
    }

    // Ranked search supporting Messier ("M31", "M 031"), NGC/IC ("NGC 7000", "ngc224"),
    // and common names ("Andromeda", "Orion Nebula", "Horsehead", "Pleiades").
    std::vector<const DsoObject *> search(const std::string &query, size_t limit = 10) const {
        std::vector<const DsoObject *> out;
        if (objects_.empty() || limit == 0) return out;

        const std::string q_norm = normalize_query(query);
        const std::string q_low = to_lower(query);
        // Trim leading/trailing spaces on q_low
        size_t l = 0, r = q_low.size();
        while (l < r && std::isspace(static_cast<unsigned char>(q_low[l]))) ++l;
        while (r > l && std::isspace(static_cast<unsigned char>(q_low[r - 1]))) --r;
        const std::string q_trim = q_low.substr(l, r - l);

        if (q_trim.empty()) {
            // Return top popular Messier / named highlights when query is empty.
            static const char *kFeatured[] = {
                "M31", "M42", "M45", "M13", "M51", "M81", "M8", "M27", "M57", "NGC7000", "B33", "M1"
            };
            for (const char *tag : kFeatured) {
                std::string k = normalize_query(tag);
                for (const auto &obj : objects_) {
                    if (obj.key_messier == k || obj.key_id == k) {
                        out.push_back(&obj);
                        break;
                    }
                }
                if (out.size() >= limit) break;
            }
            return out;
        }

        struct Scored { int score; size_t idx; };
        std::vector<Scored> matches;
        matches.reserve(64);

        for (size_t i = 0; i < objects_.size(); ++i) {
            const auto &o = objects_[i];
            int score = -1;
            if (!o.key_messier.empty() && o.key_messier == q_norm) {
                score = 1000;
            } else if (!o.key_id.empty() && o.key_id == q_norm) {
                score = 950;
            } else if (!o.key_common.empty() && o.key_common == q_trim) {
                score = 920;
            } else if (!o.key_messier.empty() && o.key_messier.rfind(q_norm, 0) == 0) {
                score = 800;
            } else if (!o.key_id.empty() && o.key_id.rfind(q_norm, 0) == 0) {
                score = 750;
            } else if (!o.key_common.empty()) {
                auto pos = o.key_common.find(q_trim);
                if (pos != std::string::npos) {
                    // Word-boundary prefix match ranks higher than mid-word match.
                    bool word_start = (pos == 0 || !std::isalnum(static_cast<unsigned char>(o.key_common[pos - 1])));
                    score = word_start ? 700 : 500;
                    if (!o.messier.empty()) score += 40;
                }
            }
            if (score >= 0) {
                // Slight tie-break favoring brighter & earlier-cataloged objects.
                matches.push_back({score, i});
            }
        }

        std::stable_sort(matches.begin(), matches.end(), [](const Scored &a, const Scored &b) {
            if (a.score != b.score) return a.score > b.score;
            return a.idx < b.idx;
        });

        out.reserve(std::min(limit, matches.size()));
        for (size_t i = 0; i < matches.size() && i < limit; ++i)
            out.push_back(&objects_[matches[i].idx]);
        return out;
    }

private:
    std::vector<DsoObject> objects_;
};

} // namespace astro
