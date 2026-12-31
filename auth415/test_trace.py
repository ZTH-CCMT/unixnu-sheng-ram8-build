"""Exercise the release trace formatter, never reading a real log or account."""
import os
from pathlib import Path
import subprocess
from assets import trace_command
text = trace_command().decode('utf8')
assert not any(x in text for x in ('-secureTokenOn','-secureTokenOff','sudo ', '-password'))
awk = text.split('observe(){',1)[1].split("awk '\n",1)[1].split("\n'\n",1)[0]
exe = str(Path(os.environ['ProgramFiles'])/'Git/usr/bin/awk.exe') if os.name=='nt' else '/usr/bin/awk'
assert text.count("osascript") == 1 and "POSIX path of (choose file" in text
def run(rows,target=""):
    data=''.join('2026-12-31 01:20:00.001 Df '+s+' synthetic_private_marker\n' for s in rows)
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        program=Path(d)/"timeline.awk"
        program.write_text(awk+"\n",encoding="utf-8")
        result=subprocess.run([exe,"-f",str(program)],text=True,capture_output=True,input=data,check=True,
                              env=dict(os.environ,UX_TARGET=target),timeout=10)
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

target="/Applications/Example 1.app"
req="coreauthd[71:1] DeviceAdminAuthentication (satisfied: 1)"
for value,expected in (("accepted","allow"),("rejected","deny"),("deferred","unknown")):
    msg="syspolicyd[72:2] "+target+" assessment "+value
    res=run([req,msg],target)
    assert "target_policy="+expected in res and target not in res
    for wrong in (target+"2", "/Elsewhere"+target, "<private>"):
        assert "target_policy=unknown" in run([req,msg.replace(target,wrong)],target)
    assert "target_policy=" not in run([msg])
assert "policy_allow_lines=1" in run([req,"syspolicyd[72:2] example assessment accepted"])
assert "policy_deny_lines=1" in run([req,"syspolicyd[72:2] example assessment rejected"])
assert "policy_other_lines=1" in run([req,"syspolicyd[72:7] unrelated background activity"])
pkg="/Users/test/Example.pkg"
assert "install_fail_lines=1" in run([req,"installd[84:1] synthetic operation failed"])
assert "install_fail_lines=0" in run([req])
assert "target_install=unknown" in run([req,"installd[84:1] operation failed"],pkg)
assert "target_install=failed" in run([req,"installd[84:1] "+pkg+" operation failed"],pkg)
assert "target_install=succeeded" in run(["system_installd[1:2] "+pkg+" installation succeeded"],pkg)
assert "first_window_error=no_method" in run(["opendirectoryd[1:2] no auth methods available","coreauthd[1:2] PasscodeRejected"])
print("PASS separated assessment, target matching, unrelated activity and installer outcomes")

# The two shipped parsers must accept and reject exactly the same disk listings.
body=Path(__file__).with_name("enroll-current.sh").read_text(encoding="utf-8")
parser=text[text.index("data_match() {"):text.index("same_view(){")]
assert parser.replace('listUsers "$1"','listUsers /System/Volumes/Data') in body
bash = str(Path(os.environ['ProgramFiles'])/'Git/bin/bash.exe') if os.name=='nt' else '/bin/bash'
shell=text[text.index('running(){'):text.index('# Decision counts')]
shell=shell.replace('/bin/ps -ww -U "$me" -o comm=', 'fake_list')
for input_names,want in (('/Applications/A.app/Contents/MacOS/A','seen'),
                         ('/Applications/B.app/Contents/MacOS/A','not_seen')):
    stub='fake_list(){ echo "$STUB"; }\nexecutable=/Applications/A.app/Contents/MacOS/A\n'
    out=subprocess.run([bash,'-s'], text=True, capture_output=True, check=True,
        input=stub+shell+'\nrunning\n',env=dict(os.environ,STUB=input_names))
    assert out.stdout.strip()==want and not out.stderr, out
print("PASS account and trace parsers agree, process check rejects same-name app elsewhere")
