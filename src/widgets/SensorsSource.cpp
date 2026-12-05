#include "widgets/SensorsSource.h"

#include <dirent.h>
#include <fnmatch.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <system_error>

#include "util/Log.h"

namespace {

std::string readLine(const std::string& path) {
    std::ifstream f(path);
    std::string s;
    std::getline(f, s);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
        s.pop_back();
    return s;
}

// temp<N>_input → N, or -1.
int tempIndex(const std::string& fname) {
    if (fname.rfind("temp", 0) != 0) return -1;
    const size_t us = fname.find("_input");
    if (us == std::string::npos) return -1;
    const std::string num = fname.substr(4, us - 4);
    if (num.empty() ||
        !std::all_of(num.begin(), num.end(),
                     [](unsigned char c) { return std::isdigit(c); }))
        return -1;
    return std::atoi(num.c_str());
}

} // namespace

void SensorsSource::enumerate() {
    DIR* d = opendir("/sys/class/hwmon");
    if (!d) {
        logf("sensors: /sys/class/hwmon not readable");
        return;
    }
    std::map<std::string, int> nameCount;  // dedup display labels
    while (dirent* e = readdir(d)) {
        if (std::strncmp(e->d_name, "hwmon", 5) != 0) continue;
        const std::string dir = std::string("/sys/class/hwmon/") + e->d_name;
        const std::string chip = readLine(dir + "/name");

        // Find this chip's temp inputs; prefer a "Package"-labelled one.
        DIR* cd = opendir(dir.c_str());
        if (!cd) continue;
        std::string firstPath, firstLabel;
        int firstIdx = 1 << 30;
        std::string pkgPath, pkgLabel;
        while (dirent* f = readdir(cd)) {
            const int idx = tempIndex(f->d_name);
            if (idx < 0) continue;
            const std::string base = dir + "/temp" + std::to_string(idx);
            const std::string label = readLine(base + "_label");
            if (idx < firstIdx) {
                firstIdx = idx;
                firstPath = base + "_input";
                firstLabel = label;
            }
            std::string low = label;
            std::transform(low.begin(), low.end(), low.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            if (low.find("package") != std::string::npos) {
                pkgPath = base + "_input";
                pkgLabel = label;
            }
        }
        closedir(cd);
        if (firstPath.empty()) continue;

        Sensor s;
        s.path = pkgPath.empty() ? firstPath : pkgPath;
        const std::string lbl = pkgPath.empty() ? firstLabel : pkgLabel;
        std::string display = !lbl.empty() ? lbl : (chip.empty() ? "sensor" : chip);
        if (int n = ++nameCount[display]; n > 1)
            display += " #" + std::to_string(n);
        // Apply label filters (glob patterns): skip hidden, and if an include
        // list is set keep only matching labels.
        const auto matchAny = [&](const std::vector<std::string>& pats) {
            for (const std::string& p : pats)
                if (fnmatch(p.c_str(), display.c_str(), 0) == 0) return true;
            return false;
        };
        if (matchAny(hide_)) continue;
        if (!include_.empty() && !matchAny(include_)) continue;
        s.label = display;
        sensors_.push_back(std::move(s));
    }
    closedir(d);
    std::sort(sensors_.begin(), sensors_.end(),
              [](const Sensor& a, const Sensor& b) { return a.label < b.label; });
    logf("sensors: %zu sensor(s) enumerated", sensors_.size());
}

void SensorsSource::setFilter(std::vector<std::string> include,
                              std::vector<std::string> hide) {
    include_ = std::move(include);
    hide_ = std::move(hide);
}

void SensorsSource::start(int intervalMs) {
    intervalMs_ = intervalMs > 0 ? intervalMs : 3000;
    enumerate();
    try {   // see ExecSource::start: a refused thread must not abort the daemon
        thread_ = std::thread([this] { run(); });
    } catch (const std::system_error& e) {
        logf("sensors: cannot start the reader thread: %s", e.what());
    }
}

void SensorsSource::run() {
    while (!stop_.load()) {
        std::vector<Reading> out;
        out.reserve(sensors_.size());
        for (const Sensor& s : sensors_) {
            if (stop_.load()) return;   // each read may block; stop between them
            const std::string v = readLine(s.path);
            if (v.empty()) continue;
            out.push_back({s.label, std::atof(v.c_str()) / 1000.0});
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            latest_ = std::move(out);
        }
        for (long long slept = 0; slept < intervalMs_ && !stop_.load(); slept += 50)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

std::vector<SensorsSource::Reading> SensorsSource::latest() {
    std::lock_guard<std::mutex> lk(mu_);
    return latest_;
}

SensorsSource::~SensorsSource() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
}
