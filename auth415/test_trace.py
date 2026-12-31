"""Exercise the release trace formatter, never reading a real log or account."""
import os
from pathlib import Path
import subprocess
from assets import trace_command
text = trace_command().decode('utf8')
assert not any(x in text for x in ('-secureTokenOn','-secureTokenOff','sudo ', 'osascript', '-password'))
awk = text.split('observe(){',1)[1].split("awk '\n",1)[1].split("\n'\n",1)[0]
exe = str(Path(os.environ['ProgramFiles'])/'Git/usr/bin/awk.exe') if os.name=='nt' else '/usr/bin/awk'
def run(rows):
    data=''.join('2026-12-31 01:20:00.001 Df '+s+' synthetic_private_marker\n' for s in rows)
    result=subprocess.run([exe,awk],text=True,capture_output=True,input=data,check=True,timeout=10)
    assert not result.stderr and 'synthetic_private_marker' not in result.stdout
    return result.stdout
result=run(['kernel[0:1] UXToken store=1 source=0 error=2 next=2',
            'kernel[0:1] UXToken request=75 result=0',
            'opendirectoryd[9:1] Post-authentication: added first user SEP credential',
            'opendirectoryd[9:2] ODRecordVerifyPasswordWithOptions ODErrorCredentialsMethodNotSupported',
            'coreauthd[2:1] DeviceAdminAuthentication (satisfied: 1)'])
for expected in ('event=source=0','event=next=2','event=result=0','event=od_first_added',
                 'event=od_method_unsupported','event=admin_satisfied','post_added=1'):
    assert expected in result,expected
assert 'logs=no_visible_rows' in run([])
assert 'event_lines_truncated=2' in run(['opendirectoryd[1:1] no auth methods available']*102)
print('PASS isolated token trace, empty log, redaction and output limit')
