// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for sheng's fixed mono input. Only the object store is simulated.
#include "NativeIOA2Audio.h"
#include "ShengAudioAbi.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #condition); std::exit(1); \
} } while (false)

struct Object {
    enum Kind { Container, Flag, Number, Text, Data } type;
    uint64_t value;
    std::string text;
    std::map<std::string, Object> fields;
    std::vector<Object> list;

    explicit Object(Kind kind = Container, uint64_t v = 0) : type(kind), value(v) {}
    static Object *withCapacity(unsigned) { return new Object; }
    static Object *withNumber(uint64_t v, unsigned) { return new Object(Number, v); }
    static Object *withCString(const char *s) {
        auto *o = new Object(Text);
        o->text = s;
        return o;
    }
    static Object *withBytes(const void *p, size_t size) {
        uint32_t v = 0;
        CHECK(size == sizeof(v));
        std::memcpy(&v, p, size);
        return new Object(Data, v);
    }
    // A deep snapshot models setProperty's retained values after release.
    bool setObject(const char *key, const Object *v) { fields[key] = *v; return true; }
    bool setObject(const Object *v) { list.push_back(*v); return true; }
    void release() { delete this; }
    const Object &at(const char *k) const {
        CHECK(fields.count(k) == 1);
        return fields.at(k);
    }
    const Object &only() const { CHECK(list.size() == 1); return list.front(); }
    uint64_t get(const char *k) const { CHECK(at(k).type == Number); return at(k).value; }
    bool readOnly() const { CHECK(at("read only").type == Flag); return at("read only").value; }
};
using OSDictionary = Object;
using OSNumber = Object;
using OSArray = Object;
using OSData = Object;
using OSString = Object;
static Object yes(Object::Flag, 1), no(Object::Flag, 0);
static Object *const kOSBooleanTrue = &yes;
static Object *const kOSBooleanFalse = &no;
#define OSSafeReleaseNULL(obj) do { if (obj) (obj)->release(); (obj) = nullptr; } while (false)
using IOReturn = int;
constexpr int kIOReturnSuccess = 0, kIOReturnBadArgument = -1;
static NativeIOA2Config gConfig{};
static NativeIOA2SharedState state{};
static NativeIOA2SharedState *gState = &state;
static void incServiceCounter(unsigned) {}
#include "properties.inc"

struct Base {
    virtual IOReturn setControlValue(uint32_t, uint32_t, uint32_t *) = 0;
};
struct Endpoint final : Base {
    Object registry;
    EndpointKind kind;
    unsigned published = 0;
    bool setProperty(const char *key, const Object *obj) {
        ++published;
        return registry.setObject(key, obj);
    }
    bool setProperty(const char *key, const char *value) {
        Object item(Object::Text);
        item.text = value;
        return setProperty(key, &item);
    }
    bool setProperty(const char *key, uint64_t value, unsigned) {
        Object item(Object::Number, value);
        return setProperty(key, &item);
    }
    #include "endpoint.inc"
    Endpoint(EndpointKind k, uint32_t count) : kind(k) {
        channels = count;
        publishProperties("Host");
    }
    const Object &control() const { return registry.at("controls").only(); }
};

int main() {
    static_assert(SHENG_AUDIO_IN_CHANNELS == 1 && SHENG_AUDIO_OUT_CHANNELS == 2);
    static_assert(NATIVE_IOA2_RATE == SHENG_AUDIO_RATE);
    Endpoint mic(EndpointKind::HPMic, SHENG_AUDIO_IN_CHANNELS);
    CHECK(mic.registry.at("device UID").text == "HPMic");
    CHECK(mic.registry.at("ptyp").value == fourcc('p','m','b','i'));
    const auto &fmt = mic.registry.at("input streams").only().at("current format");
    CHECK(fmt.get("channels per frame") == 1 && fmt.get("bytes per frame") == 2);
    CHECK(fmt.get("sample rate") == (uint64_t(SHENG_AUDIO_RATE) << 32));
    CHECK(mic.control().get("class") == fourcc('d','s','r','c'));
    CHECK(mic.control().get("base class") == fourcc('s','l','c','t'));
    CHECK(mic.control().get("scope") == fourcc('i','n','p','t'));
    CHECK(mic.control().get("element") == 0);
    const uint32_t id = uint32_t(mic.control().get("control ID"));
    const auto initial = mic.control().get("value");
    CHECK(initial == fourcc('i','m','i','c'));

    // Model the legacy single-item setter for a request for several IDs.
    // Report an impossible read-back immediately instead of polling forever.
    const unsigned before = mic.published;
    const uint32_t other = fourcc('i','m','i','1');
    uint32_t out = 0;
    if (!mic.control().readOnly()) {
        const auto status = mic.setControlValue(id, other, &out);
        std::fprintf(stderr, "writable input: requested first=%08x status=%d out=%08x read=%08x\n",
                     other, status, out, unsigned(mic.control().get("value")));
        CHECK(status != kIOReturnSuccess || out == other);
    }
    CHECK(mic.control().readOnly());
    CHECK(mic.control().at("selectors").only().get("value") == initial);
    CHECK(mic.control().at("selectors").only().at("name").text == "Bottom");
    for (const auto v : {other, 0u, 0xffffffffu, fourcc('s','m','i','c')}) {
        out = 123;
        CHECK(mic.setControlValue(id, v, &out) != kIOReturnSuccess);
        CHECK(out == 123);
        CHECK(mic.setControlValue(id, v, nullptr) != kIOReturnSuccess);
    }
    CHECK(mic.setControlValue(kVolumeControlID, 70, &out) != kIOReturnSuccess);
    CHECK(mic.setControlValue(id, uint32_t(initial), &out) == kIOReturnSuccess && out == initial);
    CHECK(mic.published == before && mic.control().get("value") == initial);
    for (auto kind : {EndpointKind::Speaker, EndpointKind::Receiver}) {
        Endpoint output(kind, SHENG_AUDIO_OUT_CHANNELS);
        CHECK(output.registry.at("output streams").only().at("current format").get("channels per frame") == 2);
        CHECK(!output.control().readOnly());
        CHECK(output.control().get("scope") == fourcc('o','u','t','p'));
        CHECK(output.setControlValue(id, 50, &out) != kIOReturnSuccess);
        for (auto volume : {0u, 50u, 100u, 200u}) {
            CHECK(output.setControlValue(kVolumeControlID, volume, &out) == kIOReturnSuccess);
            CHECK(out == (volume > 100 ? 100 : volume));
            CHECK(output.control().get("value") == out && !output.control().readOnly());
            CHECK((kind == EndpointKind::Speaker ? state.speaker_volume : state.receiver_volume) == out);
        }
    }
    CHECK(mic.control().get("value") == initial && mic.published == before);
    std::puts("PASS fixed readable mono HPMic, unsupported source rejection, stereo volume");
}
