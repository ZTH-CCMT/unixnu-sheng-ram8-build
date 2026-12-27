"""Exercise the staged sheng input and scanout sources before the OS build."""
from pathlib import Path
import subprocess
import sys
import tempfile


CI = Path(__file__).resolve().parent


def run_checks(top):
    device = top / 'device'
    nvt = device / 'drivers/ShengNovatekTouch'
    flags = ['-Wall', '-Wextra', '-Werror', '-UNDEBUG']
    with tempfile.TemporaryDirectory(prefix='sheng-host-') as folder:
        exe = Path(folder) / 'touch-core.exe'
        subprocess.run(['clang', '-std=c11', '-O2', *flags, '-I', nvt,
                        CI / 'test_sheng_touch_core.c', nvt / 'NvtTouchCore.c',
                        '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=30)
        subprocess.run([sys.executable, '-B', CI / 'test_sheng_touch_board.py',
                        '--top', top], check=True, timeout=90)
        if sys.platform == 'win32':
            # MSVC targets have no Mach-O weak_import and need .exe names.
            exe = Path(folder) / 'dpu-backend.exe'
            subprocess.run(['clang++', '-std=c++17', '-O1', *flags,
                            '-Wno-ignored-attributes', '-Wno-pointer-bool-conversion',
                            '-I', top / 'UniXNU/drivers/GopFramebuffer',
                            '-I', top / 'UniXNU-sm8550-common/kits/Sm8550Platform',
                            device / 'package/tests/sheng_dpu9_backend_host.cpp',
                            '-o', exe], check=True)
            subprocess.run([exe], check=True, timeout=30)
        else:
            # Reuse the board's ASan/UBSan fixture on the macOS builder.
            subprocess.run([sys.executable, '-B', device / 'scripts/check-dpu9-backend-host.py'],
                           check=True, timeout=120)
            subprocess.run([sys.executable, '-B', device / 'scripts/check-sheng-dp-pipe-host.py'],
                           check=True, timeout=120)
        subprocess.run([sys.executable, '-B', device / 'scripts/check-sheng-dp-host.py'],
                       check=True, timeout=120)
        subprocess.run([sys.executable, '-B', CI / 'test_sheng_display_frontend.py', top],
                       check=True, timeout=120)
        for script in ('test_sheng_mic_source.py', 'test_sheng_bo.py', 'test_sheng_buttons.py',
                       'test_sheng_touch_binding.py', 'test_sheng_scanout_mode.py',
                       'test_sheng_usb_restore.py', 'test_sheng_usb_role.py', 'test_sheng_usb_core.py',
                       'test_sheng_usb_irq.py', 'test_sheng_ubwc_lifetime.py', 'test_sheng_standby.py',
                       'test_sheng_display_blank.py', 'test_sheng_display_scaled.py', 'test_sheng_direct_start.py',
                       'test_sheng_direct_mmio.py', 'test_sheng_display_stop.py', 'test_sheng_vblank_irq.py',
                       'test_sheng_backlight_wake.py'):
            subprocess.run([sys.executable, '-B', CI / script, '--top', top],
                           check=True, timeout=120)
