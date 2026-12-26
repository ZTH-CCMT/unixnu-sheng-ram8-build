import os
import pathlib
import subprocess
import tempfile


source = pathlib.Path(__file__).with_name("NativeHidInput.cpp").read_text()
start = source.index("    void touchSend() {")
end = source.index("\n    // The button driver's thread", start)
method = source[start:end].replace(
    '__asm__ volatile("dmb ish":::"memory");',
    '__atomic_thread_fence(__ATOMIC_SEQ_CST);',
)

harness = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include <set>
#include <vector>
#include <cstdio>

#define TOUCH_FINGERS 10
using IOReturn = int;
const IOReturn kIOReturnSuccess = 0, kIOReturnNoMemory = -1;
const int kIODirectionNone = 0;
uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
int native_touch_ids[12], native_touch_xs[12], native_touch_ys[12];
namespace edge { uint32_t native_touch_hid_multi[3]; }
void native_hid_input_observed(unsigned, int) {}
struct IOBufferMemoryDescriptor {
    unsigned char data[62];
    static IOBufferMemoryDescriptor *withBytes(const void *bytes, size_t size, int) {
        assert(size == 62);
        auto *buffer = new IOBufferMemoryDescriptor;
        std::memcpy(buffer->data, bytes, size);
        return buffer;
    }
};
#define OSSafeReleaseNULL(buffer) do { delete (buffer); (buffer) = nullptr; } while (0)
struct NativeHidInput {
    uint32_t lastSeq = 0;
    int prevIds[10] = {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
    int prevX[10] = {}, prevY[10] = {};
    uint32_t pendingTouchUps = 0;
    bool touchRetry = false;
    uint32_t hasActiveSlots = 0;
    bool fail = false;
    unsigned failOnAttempt = 0, attempts = 0;
    std::vector<std::vector<unsigned char>> reports;
    bool hasEventDriverCached() { return true; }
    static unsigned transformCoordinate(int value, int maximum) {
        if (value < 0) value = 0;
        if (value >= maximum) value = maximum - 1;
        return static_cast<unsigned>(static_cast<long long>(value) * 32767 / (maximum - 1));
    }
    IOReturn submitReport(IOBufferMemoryDescriptor *buffer) {
        ++attempts;
        if (fail || attempts == failOnAttempt) return -2;
        reports.emplace_back(buffer->data, buffer->data + 62);
        return kIOReturnSuccess;
    }
"""

harness += method
harness += r"""
};

void frame(NativeHidInput &device, std::initializer_list<int> ids) {
    native_touch_count = ids.size();
    unsigned index = 0;
    for (int id : ids) {
        native_touch_ids[index] = id;
        native_touch_xs[index] = id * 100;
        native_touch_ys[index] = id * 200;
        ++index;
    }
    native_touch_seq += 2;
    device.touchSend();
}

void consume(const std::vector<unsigned char> &report, std::set<int> &active) {
    unsigned count = report[61];
    assert(count <= 10);
    std::set<int> seen;
    for (unsigned index = 0; index < count; ++index) {
        const unsigned char *finger = &report[1 + index * 6];
        assert(seen.insert(finger[1]).second);
        if (finger[0] & 1) active.insert(finger[1]);
        else assert(active.erase(finger[1]) == 1);
        assert(active.size() <= 10);
    }
}

int main() {
    {
        NativeHidInput d;
        frame(d, {1});
        d.fail = true;
        frame(d, {});
        d.fail = false;
        frame(d, {1});
        assert(d.reports.size() == 3);
        assert(d.reports[1][1] == 2 && d.reports[1][2] == 1);
        assert(d.reports[2][1] == 3 && d.reports[2][2] == 1);
        assert(!d.touchRetry && d.lastSeq == native_touch_seq);
    }
    {
        // The retry can also fail. The surviving finger must never receive a lift.
        NativeHidInput d;
        frame(d, {1,2});
        d.fail = true;
        frame(d, {2});
        assert(d.hasActiveSlots && d.touchRetry);
        frame(d, {2,1});
        assert(d.reports.size() == 1 && d.touchRetry);
        d.fail = false;
        d.touchSend();
        assert(d.reports.size() == 3 && d.lastSeq == native_touch_seq);
        auto middle = d.reports[1];
        assert(middle[61] == 2 && middle[1] == 2 && middle[2] == 1);
        assert(middle[7] == 3 && middle[8] == 2);
        assert(d.reports[2][61] == 2 && d.reports[2][7] == 3 && d.reports[2][8] == 1);
    }
    {
        // An acknowledged release is not sent again if the following DOWN fails.
        NativeHidInput d;
        frame(d, {1});
        d.failOnAttempt = 2;
        frame(d, {});
        assert(d.hasActiveSlots && d.touchRetry);
        d.failOnAttempt = 4;
        frame(d, {1});
        assert(d.touchRetry && !d.hasActiveSlots && d.lastSeq != native_touch_seq);
        assert(d.reports.size() == 2 && d.reports[1][1] == 2);
        d.touchSend();
        assert(d.reports.size() == 3 && d.reports[2][1] == 3);
        assert(!d.touchRetry && d.hasActiveSlots && d.lastSeq == native_touch_seq);
    }
    {
        // A different ID fits with the pending UP in a single ordinary report.
        NativeHidInput d;
        frame(d, {1});
        d.fail = true;
        frame(d, {});
        d.fail = false;
        frame(d, {2});
        assert(d.reports.size() == 2 && d.reports[1][61] == 2);
        assert(d.reports[1][1] == 2 && d.reports[1][2] == 1);
        assert(d.reports[1][7] == 3 && d.reports[1][8] == 2);
    }
    {
        NativeHidInput device;
        std::set<int> active;
        frame(device, {1,2,3,4,5,6,7,8,9,10});
        consume(device.reports.back(), active);
        frame(device, {2,3,4,5,6,7,8,9,10,11});
        auto report = device.reports.back();
        assert(report[1] == 2 && report[2] == 1 && report[61] == 10);
        consume(report, active);
        assert(active.size() == 9 && !active.count(1) && !active.count(11));
        frame(device, {2,3,4,5,6,7,8,9,10,11});
        consume(device.reports.back(), active);
        assert(active.size() == 10 && active.count(11));
    }
    {
        NativeHidInput device;
        frame(device, {1});
        auto previous = device.reports.back();
        device.fail = true;
        frame(device, {});
        assert(device.prevIds[0] == 1 && device.touchRetry);
        device.fail = false;
        if (device.touchRetry) device.touchSend();
        auto report = device.reports.back();
        assert(report[61] == 1 && report[1] == 2 && report[2] == 1);
        assert(std::memcmp(&report[3], &previous[3], 4) == 0);
        assert(device.prevIds[0] == -1 && !device.touchRetry);
        // Combined device in touch-split mode never sets touchRetry, so tick must not emit duplicate reports.
        NativeHidInput combined;
        assert(!combined.touchRetry);
        if (combined.touchRetry) combined.touchSend();
        assert(combined.reports.empty());
    }
    {
        NativeHidInput device;
        frame(device, {});
        assert(device.reports.empty());
        frame(device, {1});
        assert(device.reports.back()[1] == 3);
        frame(device, {});
        assert(device.reports.back()[1] == 2);
        size_t count = device.reports.size();
        frame(device, {});
        assert(device.reports.size() == count);
    }
    {
        NativeHidInput device;
        frame(device, {1,2,3,4,5,6,7,8,9,10});
        frame(device, {});
        auto report = device.reports.back();
        assert(report[61] == 10);
        for (unsigned index = 0; index < 10; ++index)
            assert(report[1 + index * 6] == 2);
    }
    {
        NativeHidInput device;
        std::set<int> active;
        frame(device, {1,2,3,4,5,6,7,8,9,10});
        consume(device.reports.back(), active);
        frame(device, {11,12,1,2,3,4,5,6,7,8,9,10});
        auto report = device.reports.back();
        assert(report[61] == 10);
        consume(report, active);
        assert(active == (std::set<int>{1,2,3,4,5,6,7,8,9,10}));
    }
    {
        // Duplicate upstream ID must not occupy two slots or evict a still-down contact.
        NativeHidInput device;
        std::set<int> active;
        frame(device, {1,2,3,4,5,6,7,8,9,12});
        consume(device.reports.back(), active);
        frame(device, {12,12,2,3,4,5,6,7,8,9});
        auto report = device.reports.back();
        assert(report[61] == 10);
        consume(report, active);
        assert(active == (std::set<int>{2,3,4,5,6,7,8,9,12}));
    }
    {
        // Negative upstream ID must be ignored and never enter prevIds.
        NativeHidInput device;
        std::set<int> active;
        frame(device, {-1, 2});
        consume(device.reports.back(), active);
        assert(active == (std::set<int>{2}));
        frame(device, {});
        consume(device.reports.back(), active);
        assert(active.empty());
    }
    std::puts("touchSend host regression: PASS");
}
"""

with tempfile.TemporaryDirectory() as directory:
    test_source = pathlib.Path(directory) / "test.cpp"
    executable = pathlib.Path(directory) / ("test.exe" if os.name == "nt" else "test")
    test_source.write_text(harness)
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
                    str(test_source), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
