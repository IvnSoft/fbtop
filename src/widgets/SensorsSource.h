#pragma once
// Reads /sys/class/hwmon temperature sensors on a background thread. Some
// sensors (EC/ACPI/SMBus-backed) block for up to ~15ms per read (measured in
// the research), so this must never run on the render loop. Enumerates once at
// startup (one representative sensor per chip: the "Package" temp for CPUs,
// else the chip's first temp), then samples on a slow cadence.
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class SensorsSource {
public:
    struct Reading {
        std::string label;
        double tempC = 0;
    };

    ~SensorsSource();
    SensorsSource() = default;
    SensorsSource(const SensorsSource&) = delete;
    SensorsSource& operator=(const SensorsSource&) = delete;

    // Optional label filters, applied at enumeration. Call before start().
    void setFilter(std::vector<std::string> include, std::vector<std::string> hide);
    void start(int intervalMs);
    [[nodiscard]] std::vector<Reading> latest();
    // Stop soon, without waiting: lets a reload wind several sensor threads
    // down in parallel (a sysfs read can block on a slow EC) before the
    // destructors join them one by one.
    void requestStop() { stop_.store(true); }

private:
    struct Sensor {
        std::string path;    // temp*_input to read
        std::string label;   // display label (deduped)
    };
    void enumerate();
    void run();

    std::vector<Sensor> sensors_;
    std::vector<std::string> include_, hide_;   // label filters
    int intervalMs_ = 3000;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::mutex mu_;
    std::vector<Reading> latest_;
};
