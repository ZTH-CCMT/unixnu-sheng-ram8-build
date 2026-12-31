#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Integrate only the verified FV provider for macOS, pinned to the tested upstream revision."""
from pathlib import Path
import argparse
import assets
import subprocess

AKS = '25b0619fcd700be9e3d0289c7a6b7404a6f69df5'
CORE = '8d507acef18c003e276199af3a72edecf27fa881'
PROVIDER = 'ff9e80ece9b85e86cb12888af9e7ecc09c7735e5'
GUARD = '#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX\n'

def verify(repo, rev, rel):
    def git(*args):
        return subprocess.check_output(['git','-C',str(repo),*args],text=True).strip()
    if git('rev-parse','HEAD') != rev or git('status','--porcelain','--',rel):
        raise ValueError(f'Unexpected revision or changes to {rel}')
    return repo / rel

def once(s, before, after):
    if s.count(before) != 1:
        raise ValueError('Unrecognized input near '+repr(before[:55]))
    return s.replace(before,after,1)

def provider(text):
    # Exact source slices at PROVIDER only. Never import OP's device identity,
    # keychain, screen lock, account reader, entitlement table or platform drivers.
    lines = text.splitlines(keepends=True)
    def part(a,b):
        return ''.join(lines[a-1:b])+'\n'
    result = part(1,2) + '// Copyright (c) 2026 yzddMr6 and contributors. See auth415/LICENSE.\n'
    result += '// OnePlusPad-2pro-macOS, KeyStoreStandIn.cpp @ '+PROVIDER+'\n'
    result += 'namespace sheng_auth415 {\n'
    for a,b in ((121,122),(126,126),(132,134),(143,144),  # protocol and access policy
                (183,216),(968,1031),(1043,1081),          # upstream utilities
                (1372,1508),(1517,1539),                   # external arguments and DER
                (1599,2014),(2487,2496)):                  # software provider and entitlement check
        result += part(a,b)
    result = once(result, 'copyin(static_cast<user_addr_t>(addr), data, len)',
                  'native_aks_keybag_copyin(addr, data, len)')
    result += '''
// Open-time permission is only an upper bound. Recheck the current caller
// at dispatch too. A transferred client alone cannot confer any permissions.
uint32_t permissions(task_t task) {
    if (!task || kauth_getuid() != 0 ||
        !hasEntitlement(task, "com.apple.keystore.filevault"))
        return 0;
    return kCapFileVault | (hasEntitlement(task, "com.apple.keystore.domain.select")
                            ? kCapDomainSelect : 0u);
}

bool handles(uint32_t selector, const IOExternalMethodArguments *args) {
    if (selector == kSelFvSetProtection)
        return args && args->scalarInput && args->scalarInputCount == 4 &&
               args->scalarInput[0] == kFvOpBindAccessToken;
    return (selector >= kSelFvNewVek && selector <= kSelFvGetSize) ||
           selector == kSelFvGetBlobState;
}

class Requests final {
    const uint32_t caps;
    bool hasCap(uint32_t cap) const { return (caps & cap) == cap; }
'''
    result += part(2880,3106) + part(3503,3526)
    result += '''
public:
    explicit Requests(uint32_t opened) : caps(opened & permissions(current_task())) {}
    IOReturn perform(uint32_t selector, IOExternalMethodArguments *args) const {
        if (!hasCap(kCapFileVault)) return kIOReturnNotPermitted;
        if (!args || !handles(selector, args)) return kIOReturnBadArgument;
        switch (selector) {
'''
    result += part(3751,3764)
    result += '''
        default: return kIOReturnBadArgument;
        }
    }
};
} // namespace sheng_auth415
'''
    return result

def integrate(stock, upstream):
    glue = '''
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/task.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/crypto/sha2.h>
#include <sys/kauth.h>
#include <libkern/libkern.h>
'''
    anchor = '#include "NativeKeyStoreRefKey.h"\n'
    stock = once(stock,anchor,anchor+GUARD+glue+'#endif\n')
    anchor = 'class AppleKeyStoreUserClient final : public IOUserClient {'
    stock = once(stock,anchor,GUARD+provider(upstream)+'#endif\n\n'+anchor)
    anchor = '    OSDeclareDefaultStructors(AppleKeyStoreUserClient)\npublic:\n'
    stock = once(stock,anchor,anchor+GUARD+'''private:
    uint32_t fvPermissions = 0;
public:
    void setFVCaller(task_t task) { fvPermissions = sheng_auth415::permissions(task); }
    IOReturn fvRequest(uint32_t selector, IOExternalMethodArguments *args) {
        if (!(fvPermissions & sheng_auth415::kCapFileVault)) return kAksNotPermitted;
        if (!keybagModeEnabled()) return kAksUnsupported;
        {
            KeybagLockGuard guard;
            if (!gKeybag.isInitialized()) return kAksUnsupported;
            if (gKeybag.isCorrupted()) return kAksNotPermitted;
        }
        // Never hold the existing keybag lock across the verifier or IOKit.
        return sheng_auth415::Requests(fvPermissions).perform(selector, args);
    }
#endif
''')
    anchor = '        if (!args) rc = kAksError;\n        else switch (selector) {'
    stock = once(stock,anchor,'        if (!args) rc = kAksError;\n'+GUARD+'''        else if (sheng_auth415::handles(selector, args)) {
            rc = fvRequest(selector, args);
            // Only the operation and status may be recorded, never input fields.
            native_aks_call(selector, (int32_t)rc);
            // Keep failure samples available even after heavy normal traffic.
            static uint32_t successCount = 0, failureCount = 0;
            if (__atomic_fetch_add(rc ? &failureCount : &successCount, 1u, __ATOMIC_RELAXED) < 24u)
                IOLog("UXToken request=%u result=%u\\n", (unsigned)selector, (unsigned)rc);
            return rc;
        }
#endif
        else switch (selector) {''')
    anchor = '        if (!client->start(this))'
    return once(stock,anchor,GUARD+'        client->setFVCaller(task);\n#endif\n'+anchor)

def runtime(code):
    name = 'org.unixnu.securetoken-disable.plist'
    before = "            (jobs / '"+name+"').write_bytes(\n                plistlib.dumps(securetoken_disable_job(), fmt=plistlib.FMT_XML))\n"
    # Replace the file on Data, since omission in a later add-on leaves a stale job.
    after = ("            (jobs / " + repr(name) + ").write_bytes(" + repr(assets.receipt()) + ")\n")
    out = once(code,before,after)
    insert = "            directories = ['Library/LaunchDaemons', jobs]\n"
    app = ("            account = work / 'account-helper'\n"
           "            account.mkdir()\n"
           "            cli = account / " + repr(assets.COMMAND) + "\n"
           "            cli.write_bytes(" + repr(assets.desktop_command()) + ")\n"
           "            cli.chmod(0o755)\n"
           "            trace = account / " + repr(assets.TRACE) + "\n"
           "            trace.write_bytes(" + repr(assets.trace_command()) + ")\n"
           "            trace.chmod(0o755)\n"
           "            directories += ['Applications', account]\n")
    out = once(out,insert,insert+app)
    compile(out,'build-boot-runtime.py','exec')
    return out

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('core',type=Path)
    ap.add_argument('reference',type=Path)
    args = ap.parse_args()
    driver = verify(args.core/'drivers/AppleKeyStoreState',AKS,'NativeKeyStoreEvents.cpp')
    seed = verify(args.core,CORE,'scripts/build-boot-runtime.py')
    ref = verify(args.reference,PROVIDER,'drivers/common/platform/KeyStoreStandIn.cpp')
    patched = integrate(driver.read_text(),ref.read_text())
    jobs = runtime(seed.read_text())
    driver.write_text(patched)
    seed.write_text(jobs)
    print('Patched macOS verified FV handling and retired the previous disable job on Data. Account helper is manual only.')

if __name__ == '__main__':
    main()
