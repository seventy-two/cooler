#include "driver.h"

#include <windows.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>

namespace cooler {
namespace {

constexpr unsigned long long kTick = 1000;     // read the liquid, set speeds
constexpr unsigned long long kColour = 2000;   // send the colour again
constexpr unsigned long long kRetry = 5000;    // after losing the controller
constexpr unsigned long long kIcue = 3000;     // look for iCUE
constexpr int kMaxFailures = 3;                // ticks in a row before letting go

unsigned long long now() { return GetTickCount64(); }

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof(buf), f, ap);
    va_end(ap);
    return buf;
}

}  // namespace

Driver::Driver(std::function<void()> wake, std::function<void(const std::string&)> log)
    : wake_(std::move(wake)), log_(std::move(log)) {
    thread_ = std::thread([this] { run(); });
}

Driver::~Driver() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        quit_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void Driver::SetLights(const Lights& l) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (lights_ == l) return;
        lights_ = l;
        lightsChanged_ = true;
    }
    cv_.notify_all();
}

void Driver::Reconnect() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        reconnect_ = true;
    }
    cv_.notify_all();
}

void Driver::SetTestFanDuty(int duty) {
    std::lock_guard<std::mutex> lk(mu_);
    testFanDuty_ = duty;
}

void Driver::SetTestLeds(int n) {
    std::lock_guard<std::mutex> lk(mu_);
    testLeds_ = n;
    lightsChanged_ = true;
}

void Driver::Abandon() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        abandon_ = quit_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

std::future<Reading> Driver::Read() {
    auto done = std::make_shared<std::promise<Reading>>();
    auto f = done->get_future();
    {
        std::lock_guard<std::mutex> lk(mu_);
        jobs_.push_back([this, done](Link& link, const HidInfo& info) {
            Reading r;
            r.name = info.name;
            r.hasPump = info.hasPump;
            if (!driving_ && IcueRunning())
                r.error = "iCUE is running. Close it first: two programs driving the controller trip each other up.";
            else if (info.path.empty()) r.error = "No Corsair Commander Core found.";
            else if (!link.Open()) r.error = link.Error();
            else ReadAll(link, r);
            if (r.ok && driving_) saved_ = r;
            done->set_value(r);
        });
    }
    cv_.notify_all();
    return f;
}

std::future<std::pair<std::string, Reading>> Driver::Apply(const Curve& pump, const Curve& fans) {
    auto done = std::make_shared<std::promise<std::pair<std::string, Reading>>>();
    auto f = done->get_future();
    {
        std::lock_guard<std::mutex> lk(mu_);
        jobs_.push_back([this, done, pump, fans](Link& link, const HidInfo& info) {
            Reading after;
            std::string err = IcueRunning()        ? "iCUE is running. Close it first."
                              : info.path.empty() ? "No Corsair Commander Core found."
                                                  : ApplyOn(link, info, pump, fans, after);
            if (after.ok && driving_) saved_ = after;  // run the new curves from now on
            done->set_value({err, after});
        });
    }
    cv_.notify_all();
    return f;
}

DriveStatus Driver::Status() {
    std::lock_guard<std::mutex> lk(mu_);
    return status_;
}

void Driver::say(const std::string& line) {
    if (log_) log_(line);
}

void Driver::setNote(const std::string& note) {
    std::lock_guard<std::mutex> lk(mu_);
    status_.note = note;
}

// runJob runs a read or save: on the open link when driving, otherwise in
// a session of its own (software mode, then back to hardware).
void Driver::runJob(Job& job) {
    if (driving_ && link_) {
        job(*link_, info_);
        return;
    }
    Link failed(L"");
    auto found = FindCoolers();
    if (found.empty()) {
        job(failed, HidInfo{});  // still answer, with the error
        return;
    }
    Link link(found[0].path);
    bool woke = link.Open() && link.Send(cmd::kSoftwareMode);
    job(link, found[0]);
    if (woke) link.Send(cmd::kHardwareMode);
}

bool Driver::start() {
    auto found = FindCoolers();
    if (found.empty()) {
        setNote("No Corsair Commander Core found.");
        return false;
    }
    info_ = found[0];
    link_ = std::make_unique<Link>(info_.path);
    if (!link_->Open() || !link_->Send(cmd::kSoftwareMode)) {
        setNote("Couldn't take over the controller: " + link_->Error());
        say("start: " + link_->Error());
        link_.reset();
        return false;
    }
    Reading r;
    r.name = info_.name;
    r.hasPump = info_.hasPump;
    if (!ReadAll(*link_, r)) {
        setNote("Couldn't read the controller: " + r.error);
        say("start: read failed: " + r.error);
        link_->Send(cmd::kHardwareMode);
        link_.reset();
        return false;
    }
    saved_ = r;
    std::vector<int> leds;
    if (auto p = link_->ReadEndpoint(ep::kLedCounts)) leds = ParseLedCounts(*p);
    std::string ledText;
    for (int n : leds) ledText += " " + std::to_string(n);
    say("start: software mode, " + r.name + " firmware " + r.firmware + ", LEDs per channel:" + ledText);
    {
        std::lock_guard<std::mutex> lk(mu_);
        status_.leds = leds;
        status_.note.clear();
    }
    driving_ = true;
    failures_ = 0;
    colourAt_ = 0;
    return true;
}

void Driver::stop() {
    if (link_) {
        bool ok = link_->Send(cmd::kHardwareMode);
        say(ok ? "stop: handed back to hardware mode" : "stop: hardware mode refused: " + link_->Error());
    }
    link_.reset();
    driving_ = false;
    std::lock_guard<std::mutex> lk(mu_);
    status_.driving = false;
    status_.duty.clear();
}

bool Driver::tick(bool colour) {
    Lights l;
    int testDuty, testLeds;
    {
        std::lock_guard<std::mutex> lk(mu_);
        l = lights_;
        testDuty = testFanDuty_;
        testLeds = testLeds_;
    }
    auto temps = link_->ReadEndpoint(ep::kTemps);
    auto speeds = link_->ReadEndpoint(ep::kSpeeds);
    std::optional<double> liquid;
    if (temps) {
        auto t = ParseTemps(*temps);
        if (!t.empty() && info_.hasPump) liquid = t[0];
    }
    // Each channel as the controller would run it, from what it has saved.
    const Reading& s = saved_;
    std::vector<std::pair<int, int>> duties;
    std::vector<int> dutyBy(s.modes.size(), -1);
    for (size_t ch = 0; ch < s.modes.size(); ch++) {
        const bool pump = info_.hasPump && ch == size_t(kPump);
        if (!pump && (ch >= s.connected.size() || !s.connected[ch])) continue;
        int d = SoftwareDuty(s.modes[ch], ch < s.fixed.size() ? s.fixed[ch] : -1,
                             ch < s.curves.size() ? &s.curves[ch] : nullptr, liquid, pump);
        if (!pump && testDuty >= 0) d = testDuty;
        duties.push_back({int(ch), d});
        dutyBy[ch] = d;
    }
    bool ok = link_->WriteEndpointBlind(ep::kSpeedsNow, EncodeSpeedsNow(duties));
    std::string err = ok ? "" : "speeds: " + link_->Error();
    if (ok && colour) {
        Bytes frame = ColourFrame(l.r, l.g, l.b, l.brightness, testLeds >= 0 ? std::min(testLeds, kMaxLeds) : kMaxLeds);
        frame.resize(size_t(kMaxLeds) * 3, 0);  // the rest dark
        ok = link_->WriteEndpointBlind(ep::kColours, frame);
        if (!ok) err = "colour: " + link_->Error();
    }
    if (!temps) ok = false, err = "temperature: " + link_->Error();
    std::string line = liquid ? fmt("tick %.1fC", *liquid) : std::string("tick no-liquid");
    for (auto [ch, d] : duties) line += fmt(" ch%d=%d%%", ch, d);
    if (speeds) {
        line += " rpm";
        for (int r : ParseSpeeds(*speeds)) line += fmt(" %d", r);
    }
    if (colour) line += fmt(" colour #%02x%02x%02x@%d", l.r, l.g, l.b, l.brightness);
    if (!ok) line += " FAILED " + err;
    say(line);
    {
        std::lock_guard<std::mutex> lk(mu_);
        status_.driving = true;
        status_.liquid = liquid;
        if (speeds) status_.rpm = ParseSpeeds(*speeds);
        status_.duty = dutyBy;
        status_.at = now();
        if (ok) status_.note.clear();
        else status_.note = "Trouble talking to the controller (" + err + ")";
    }
    return ok;
}

void Driver::run() {
    std::unique_lock<std::mutex> lk(mu_);
    unsigned long long nextTick = 0;
    while (!quit_) {
        auto wait = std::chrono::milliseconds(driving_ ? (nextTick > now() ? nextTick - now() : 0) : 500);
        cv_.wait_for(lk, wait, [this] { return quit_ || !jobs_.empty() || lightsChanged_ || reconnect_; });
        if (quit_) break;
        std::deque<Job> jobs;
        jobs.swap(jobs_);
        const bool changed = lightsChanged_, reconnect = reconnect_;
        lightsChanged_ = reconnect_ = false;
        const Lights l = lights_;
        lk.unlock();

        const auto t = now();
        if (reconnect && driving_) {
            say("reconnecting");
            stop();
            retryAt_ = 0;
        }
        if (t >= icueAt_) {
            icueAt_ = t + kIcue;
            bool was = icue_;
            icue_ = IcueRunning();
            if (icue_ && !was) say("iCUE is running: letting go");
        }
        const bool want = l.on && !icue_;
        bool news = !jobs.empty() || changed;
        if (!want && driving_) {
            stop();
            news = true;
        }
        if (want && !driving_ && t >= retryAt_) {
            if (start()) nextTick = 0;
            else retryAt_ = t + kRetry;
            news = true;
        }
        if (!want) setNote(l.on && icue_ ? "iCUE is running, so cooler has let go of the controller." : "");
        for (auto& job : jobs) runJob(job);
        if (driving_ && (now() >= nextTick || changed)) {
            const bool colour = changed || now() >= colourAt_;
            if (tick(colour)) {
                failures_ = 0;
                if (colour) colourAt_ = now() + kColour;
            } else if (++failures_ >= kMaxFailures) {
                say("too many failures: letting go, retrying soon");
                stop();
                retryAt_ = now() + kRetry;
            }
            nextTick = now() + kTick;
            news = true;
        }
        if (news && wake_) wake_();
        lk.lock();
    }
    const bool abandon = abandon_;
    lk.unlock();
    if (driving_ && !abandon) stop();
    if (abandon) say("abandoned without handing back");
    link_.reset();
    driving_ = false;
}

}  // namespace cooler
