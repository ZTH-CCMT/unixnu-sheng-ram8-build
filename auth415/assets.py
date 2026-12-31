"""Local account upgrade asset compiler. No automatic account or password changes."""
import plistlib
from pathlib import Path

JOB = 'org.unixnu.securetoken-disable.plist'
LABEL = 'org.unixnu.securetoken-disable'
COMMAND = 'UniXNU Account.command'


def receipt():
    # The old add-on physically wrote this file to /Library on Data.
    # Keep its name so the previous RunAtLoad payload is actually overwritten.
    return plistlib.dumps(dict(Label=LABEL, Disabled=True, RunAtLoad=False,
                               ProgramArguments=['/usr/bin/true']), fmt=plistlib.FMT_XML)


def desktop_command():
    body = Path(__file__).with_name('enroll-current.sh').read_text(encoding='utf-8')
    # No password prompt here. Only macOS is allowed to authenticate.
    opt = '''[ "$mode" = grant ] || stop 0 '存在已持令牌的其他管理员。只读检查完成。使用 --grant-current 才会向系统申请授权。' '''
    if body.count(opt.rstrip()) != 1:
        raise ValueError("unexpected source")
    ask = """if [ "$mode" = check ]; then
    /usr/bin/osascript -e 'display dialog "系统确认另一位管理员已持有 SecureToken。是否通过 macOS 授权给当前桌面账户？" buttons {"取消", "申请授权"} default button "取消" cancel button "取消" with title "UniXNU Account"' >/dev/null 2>&1 || stop 0 '已取消，没有修改。'
fi"""
    result = body.replace(opt.rstrip(), ask)
    hook = 'stop() {'
    if result.count(hook) != 1:
        raise ValueError("unexpected result handler")
    return result.replace(hook, '''stop() {
    if [ "$1" = 9 ]; then
        /usr/bin/osascript -e 'on run argv' -e 'display dialog (item 1 of argv) buttons {"退出", "打开用户与群组"} default button "退出" with title "UniXNU Account"' -e 'end run' "$2" 2>/dev/null | /usr/bin/grep -q '打开用户与群组' && /usr/bin/open 'x-apple.systempreferences:com.apple.Users-Groups-Settings.extension'
        exit 9
    fi
    /usr/bin/osascript -e 'on run argv' -e 'display dialog (item 1 of argv) buttons {"好"} default button 1 with title "UniXNU Account"' -e 'end run' "$2" >/dev/null 2>&1 || :
   ''').encode('utf-8')


TRACE = 'UniXNU Token Trace.command'


def trace_command():
    return Path(__file__).with_name('TokenTrace.command').read_bytes()


def build(folder):
    folder.mkdir(parents=True, exist_ok=True)
    (folder / JOB).write_bytes(receipt())
    trace = folder / TRACE
    trace.write_bytes(trace_command())
    trace.chmod(0o755)
    cli = folder / COMMAND
    cli.write_bytes(desktop_command())
    cli.chmod(0o755)


if __name__ == '__main__':
    import sys
    build(Path(sys.argv[1]))
