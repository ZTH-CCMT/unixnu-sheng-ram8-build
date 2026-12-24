"""Catch unresolved optional display imports before compiling XNU for 24A446."""
from pathlib import Path
import re
import subprocess
import sys


# These optional macOS interfaces have no provider in the pinned iPadOS link.
# Weak imports still produce undefined references in an arm64e kernel.
UNAVAILABLE = {
    'UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp': (
        'native_legacy_surface_plane_offset', 'native_legacy_surface_plane_stride',
        'native_legacy_surface_plane_width', 'native_legacy_surface_plane_height',
        'native_legacy_surface_plane_element', 'native_legacy_surface_plane_size',
        'native_legacy_surface_copy_value', 'qcom_dsi_backlight_set_level',
        'sheng_backlight_set_level', 'qcom_dsi_backlight_set_nits'),
    'device/package/LegacyDisplayProbe.cpp': (
        '__GLOBAL__sub_I_ShengExternalDisplay.cpp', 'sheng_external_display_allocate'),
    'device/package/ShengDp.cpp': ('sheng_ext_display_stats',),
    'device/package/ShengAls.c': ('sheng_als_hid_report_lux', 'sheng_als_hid_active'),
    'device/package/BootDiagExport.c': ('native_als_hid_stats',),
}


def check(top):
    errors = []
    for name, hooks in UNAVAILABLE.items():
        # XNU headers and the generated ABI header don't exist yet. The latter
        # defines NATIVE_LEGACY_MACOS only for 26C5035r. Keep source conditionals.
        source = (top / name).read_text(encoding='utf-8')
        body = re.sub(r'^[ \t]*#[ \t]*include\b.*$', '', source, flags=re.M)
        language = 'c++' if name.endswith('.cpp') else 'c'
        active = subprocess.run(
            ['clang', '-x', language, '-E', '-P', '-DKERNEL=1', '-DXNU_TARGET_OS_IOS=1', '-'],
            input=body, text=True, capture_output=True, encoding='utf-8')
        if active.returncode:
            raise SystemExit(f'{name}: {active.stderr}')
        for symbol in hooks:
            if re.search(r'\b' + re.escape(symbol) + r'\b', active.stdout):
                errors.append(f'{name}: {symbol}')
    if errors:
        raise SystemExit('Unsupported iPadOS 24A446 display imports:\n' + '\n'.join(errors))
    print('24A446 display preflight: no references to missing optional providers.')


if __name__ == '__main__':
    check(Path(sys.argv[1]))
