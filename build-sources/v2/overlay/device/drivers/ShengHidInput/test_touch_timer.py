"""Exercise the production timer/action paths and touch reports with a fake clock."""
import os
import pathlib
import subprocess
import tempfile

here = pathlib.Path(__file__).resolve().parent
source = (here / 'NativeHidInput.cpp').read_text()
# Reuse the sender test's descriptor stubs and assertions, including the ARM fence substitution.
sender = (here / 'test_touch_send.py').read_text().split('with tempfile.TemporaryDirectory()')[0]
context = {'__file__': str(here / 'test_touch_send.py')}
exec(compile(sender, 'test_touch_send.py', 'exec'), context)
action = source[source.index('    static IOReturn touchAction('):source.index('    void touchSend()')]
tick = source[source.index('    static void tick('):source.index('public:', source.index('    static void tick('))]
prefix = context['harness'].split('int main()')[0]
prefix = prefix.replace('assert(size == 62);', 'assert(size == 62 || size == 2);')
prefix = prefix.replace('new IOBufferMemoryDescriptor;', 'new IOBufferMemoryDescriptor{};')
prefix = prefix.replace('    void touchSend() {', r"""
    bool touchOnly = false, down = false, touchDeliveryActive = true;
    uint8_t buttons = 0;
    struct IOTimerEventSource {
        unsigned now = 0, due = 1000, arms = 0;
        void setTimeoutMS(unsigned ms) { due = now + ms; ++arms; }
    } clock;
    IOTimerEventSource *timer = &clock;
    using OSObject = NativeHidInput;
    #define OSDynamicCast(T, object) static_cast<T *>(object)
    static bool hasEventDriver(OSObject *, unsigned) { return true; }
    static void native_hid_live_checkpoint(OSObject *) {}
    static inline bool home = false;
    static bool native_hid_input_requested() { return home; }
    void fire() { clock.now = clock.due; tick(this, timer); }
""" + action + tick + '    void touchSend() {')
prefix = prefix.replace('    device.touchSend();',
                        '    device.touchAction(&device, nullptr, nullptr, nullptr, nullptr);')
program = prefix + r"""
int main() {
    {
        NativeHidInput d;
        d.touchDeliveryActive=false;
        frame(d, {1});
        assert(d.reports.empty() && !d.clock.arms);
    }
    {
        NativeHidInput d;
        frame(d, {1});
        frame(d, {1});
        assert(!d.clock.arms);
        d.fail = true;
        frame(d, {});
        std::printf("Combined UP failed, retry due at %u ms\n", d.clock.due);
        if (d.clock.due != 8) return 2;
        d.fail = false;
        d.fire();
        assert(!d.touchRetry && !d.pendingTouchUps && !d.hasActiveSlots);
        assert(d.reports.size() == 3 && d.reports.back()[1] == 2);
        assert(d.clock.now == 8 && d.clock.due == 1008);
    }
    {
        NativeHidInput d;
        frame(d, {1, 2});
        d.fail = true;
        frame(d, {2});
        assert(d.clock.due == 8);
        d.clock.now = 4;
        frame(d, {2});
        assert(d.clock.due == 8 && d.clock.arms == 1);
        d.fire();
        std::printf("Second failed lift, retry in %u ms\n", d.clock.due - d.clock.now);
        if (d.clock.due != 72 || !d.touchRetry) return 3;
        d.clock.now = 12;
        frame(d, {2});
        assert(d.clock.due == 72 && d.clock.arms == 2);
        d.fail = false;
        d.fire();
        assert(d.reports.back()[1] == 2 && d.reports.back()[7] == 3 && !d.touchRetry);
        d.fail = true;
        frame(d, {});
        assert(d.clock.due == 80);
    }
    for (bool split : {false, true}) {
        NativeHidInput d;
        d.touchOnly = split;
        frame(d, {1});
        d.fail = true;
        frame(d, {});
        assert(d.clock.due == 8);
        for (unsigned i = 0; i != 3; ++i) {
            d.clock.now += 4;
            const unsigned deadline = d.clock.due;
            frame(d, {});
            assert(d.clock.due == deadline);
            d.fire();
            assert(d.pendingTouchUps && d.touchRetry && d.clock.due == deadline + 64);
        }
        d.fail = false;
        d.fire();
        assert(d.clock.now == 200 && !d.pendingTouchUps && !d.touchRetry && !d.hasActiveSlots);
        assert(d.reports.size() == 2 && d.reports.back()[1] == 2);
        assert(split ? d.clock.arms == 4 : d.clock.due == 1200);
    }
    {
        NativeHidInput d;
        frame(d, {1});
        d.home = true;
        d.fire();
        d.home = false;
        d.fail = true;
        frame(d, {});
        assert(d.down && d.clock.due == 1100);
        d.fire();
        assert(!d.down && d.pendingTouchUps && d.clock.due == 1164);
        d.fail = false;
        d.fire();
        assert(!d.touchRetry && !d.pendingTouchUps && d.clock.due == 2164);
    }
    {
        NativeHidInput d;
        frame(d, {1});
        d.home = true;
        d.fire();
        d.home = false;
        assert(d.down && d.clock.due == 1100);
        d.clock.now = 1020;
        d.fail = true;
        frame(d, {});
        assert(d.clock.due == 1100 && d.clock.arms == 1);
        d.fail = false;
        d.fire();
        assert(!d.down && !d.touchRetry && d.clock.now == 1100);
        assert(d.reports.back()[0] == 2 && d.reports.back()[1] == 0);
    }
    {
        NativeHidInput d;
        d.fail = true;
        frame(d, {1});
        assert(!d.clock.arms && d.touchRetry);
        d.fail = false;
        frame(d, {1});
        d.fail = true;
        frame(d, {1});
        assert(!d.clock.arms && d.touchRetry);
        d.fail = false;
        frame(d, {});
        assert(!d.clock.arms && !d.touchRetry);
    }
    {
        NativeHidInput d;
        d.touchOnly = true;
        d.fail = true;
        frame(d, {1});
        assert(d.clock.due == 8);
        d.fire();
        assert(d.clock.due == 1008 && d.touchRetry);
        d.fail = false;
        d.fire();
        assert(!d.touchRetry && d.clock.arms == 2);
    }
    {
        NativeHidInput d;
        frame(d, {1});
        d.fail = true;
        frame(d, {});
        d.fail = false;
        d.clock.now = 4;
        frame(d, {1});
        assert(d.reports.size() == 3 && d.reports[1][1] == 2 && d.reports[2][1] == 3);
        d.fire();
        assert(d.reports.size() == 3 && d.clock.due == 1008);
    }
    std::puts("PASS combined UP, retry backoff, Home, DOWN/MOVE, split mode, same-ID recovery");
}
"""
if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as temp:
        unit = pathlib.Path(temp) / 'timer.cpp'
        exe = unit.with_suffix('.exe' if os.name == 'nt' else '')
        unit.write_text(program)
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra',
                        '-Werror', '-UNDEBUG', '-O2', str(unit), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
