"""Load the existing AKS store on an authorized late request, once per boot."""
import sys
from pathlib import Path
from integrate import once, verify, AKS

BOARD_REV = '989cd27e39b52b74dad43d1f2b20541111d936ca'
# Preserve the original open hook and its fresh-file policy. The late path
# only consumes an existing file on the same, fully mounted Data volume.
LOAD = r"""static bool native_aks_keybag_try_load(bool existingOnly) {
    enum : uint32_t { idle, reading, ready, failed };
    static volatile uint32_t state = idle;
    static dev_t boundDevice = NODEV;
    if (native_aks_keybag_enabled() <= 0 || !&native_aks_keybag_load_slots ||
        !keybag_data_ready()) return false;
    const dev_t dataDev = native_owner_data_device;
    uint32_t phase = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    if (phase != idle) return phase == ready && dataDev == boundDevice;
    if ((existingOnly && native_aks_passcode_reset() != 0) || !keybag_lock_get()) return false;
    uint32_t expected = idle;
    if (!__atomic_compare_exchange_n(&state, &expected, reading, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return expected == ready && dataDev == boundDevice;
    constexpr size_t kDual = unixnu::aks_keybag::kDualSlotBytes;
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(kDual));
    if (!buf) {
        __atomic_store_n(&state, idle, __ATOMIC_RELEASE);
        return false;
    }
    memset(buf, 0, kDual);
    int err = unixnu::aks_keybag_file::loadDualSlots(dataDev, buf);
    uint32_t next = failed;
    if (!keybag_data_ready() || dataDev != native_owner_data_device) {
        next = failed;
    } else if (err == EINTR || err == EAGAIN || err == ENOMEM ||
               (existingOnly && err == ENOENT)) {
        next = idle; // No loop. A later independent request can retry.
    } else if (err == 0 || (!existingOnly && err == ENOENT)) {
        bool present = false;
        if (existingOnly) {
            uint8_t any = 0;
            for (size_t i = 0; i < kDual; ++i) any |= buf[i];
            present = any != 0;
        }
        if (existingOnly && !present) {
            next = failed; // Never interpret an empty read as first enrollment here.
        } else if (native_aks_keybag_load_slots(buf, buf + unixnu::aks_keybag::kSlotSize) == 0) {
            boundDevice = dataDev;
            next = ready;
        }
    }
    // Diagnostic categories only. Never print paths, file data or user identifiers.
    static uint32_t reports = 0;
    if (__atomic_fetch_add(&reports, 1u, __ATOMIC_RELAXED) < 24u)
        IOLog("UXToken store=1 source=%u error=%u next=%u\n",
              (unsigned)existingOnly, (unsigned)err, (unsigned)next);
    native_aks_keybag_free_scratch(buf, kDual);
    __atomic_store_n(&state, next, __ATOMIC_RELEASE);
    return next == ready;
}
bool native_aks_prepare_existing_store(void) {
    return native_aks_keybag_try_load(true);
}"""


def patch(board, events):
    begin = board.index('static void native_aks_keybag_try_load(void) {')
    end = board.index('\n#endif\nstatic void aks_publish(', begin)
    board = once(board, board[begin:end], LOAD)
    board = once(board, '    native_aks_keybag_try_load();', '    (void)native_aks_keybag_try_load(false);')
    decl = 'extern "C" void native_aks_opened(void);'
    events = once(events, decl, decl+'\nextern "C" bool native_aks_prepare_existing_store(void);')
    anchor = '        if (!keybagModeEnabled()) return kAksUnsupported;\n        {\n            KeybagLockGuard guard;'
    new = """        if (!keybagModeEnabled()) return kAksUnsupported;
        if (!(sheng_auth415::permissions(current_task()) & sheng_auth415::kCapFileVault))
            return kAksNotPermitted;
        // IOService can be opened before Data is ready. Never hold the
        // keybag lock across file I/O. The callee serializes the load.
        if (!native_aks_prepare_existing_store()) return kIOReturnNotReady;
        {
            KeybagLockGuard guard;"""
    return board, once(events, anchor, new)


if __name__ == '__main__':
    root, core = map(Path, sys.argv[1:3])
    probe = verify(root, BOARD_REV, 'package/KeyStoreProbe.cpp')
    events = core/'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp'
    board, driver = patch(probe.read_text(),events.read_text())
    probe.write_text(board)
    events.write_text(driver)
