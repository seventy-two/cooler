// The driver: one thread that owns the controller. With the lights on it
// keeps the controller in software mode, sends the colour and runs the
// saved curves itself (the controller doesn't while software is in
// charge). With them off it only does the reads and saves asked of it,
// each in a short session, as before. Either way only this thread talks
// to the controller, so nothing interleaves.
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "controller.h"

namespace cooler {

struct Lights {
    bool on = false;
    uint8_t r = 0xA7, g = 0x8B, b = 0xFA;
    int brightness = 100;  // percent
    bool operator==(const Lights& o) const {
        return on == o.on && r == o.r && g == o.g && b == o.b && brightness == o.brightness;
    }
};

// What the driver is doing, for the window and the tray.
struct DriveStatus {
    bool driving = false;           // in software mode, lights and curves ours
    std::string note;               // why not, or what went wrong last
    std::optional<double> liquid;
    std::vector<int> rpm;           // per channel
    std::vector<int> duty;          // what was last sent per channel, -1 none
    std::vector<int> leds;          // LEDs per channel, from the controller
    unsigned long long at = 0;      // GetTickCount64 of the last tick
};

class Driver {
public:
    // wake is called (from the driver's thread) whenever there's news.
    // log, if given, gets a line per event and per tick.
    explicit Driver(std::function<void()> wake, std::function<void(const std::string&)> log = {});
    ~Driver();  // hands the controller back
    Driver(const Driver&) = delete;
    Driver& operator=(const Driver&) = delete;

    void SetLights(const Lights& l);
    // Reconnect drops the link and starts again (after sleep, say).
    void Reconnect();
    // For tests: hold every fan at this duty instead of its curve (-1: off).
    void SetTestFanDuty(int duty);
    // For tests: light only the first n LEDs (the pump's, then a fan's);
    // -1 lights them all.
    void SetTestLeds(int n);
    // For tests: stop without handing back, as if cooler had crashed.
    void Abandon();

    std::future<Reading> Read();
    std::future<std::pair<std::string, Reading>> Apply(const Curve& pump, const Curve& fans);

    DriveStatus Status();

private:
    using Job = std::function<void(Link& link, const HidInfo& info)>;
    void run();
    bool start();     // software mode, read what's saved; true when driving
    void stop();      // hand back to hardware mode
    bool tick(bool colour);
    void runJob(Job& job);
    void say(const std::string& line);
    void setNote(const std::string& note);

    std::function<void()> wake_;
    std::function<void(const std::string&)> log_;

    std::mutex mu_;
    std::condition_variable cv_;
    bool quit_ = false, abandon_ = false, reconnect_ = false;
    Lights lights_;
    bool lightsChanged_ = false;
    int testFanDuty_ = -1;
    int testLeds_ = -1;
    std::deque<Job> jobs_;
    DriveStatus status_;

    // The driver thread's own.
    std::unique_ptr<Link> link_;
    HidInfo info_;
    Reading saved_;  // modes, fixed and curves the controller has saved
    bool driving_ = false;
    int failures_ = 0;
    unsigned long long retryAt_ = 0, colourAt_ = 0, icueAt_ = 0;
    bool icue_ = false;

    std::thread thread_;
};

}  // namespace cooler
