"""Exercise native account handoff using synthetic status/authorization commands only."""
import os
from pathlib import Path
import subprocess
import unittest

SH = Path(os.environ["ProgramFiles"])/"Git/bin/bash.exe" if os.name=="nt" else Path("/bin/bash")
BODY = Path(__file__).with_name("enroll-current.sh").read_text(encoding="utf-8")
FAKE = r"""
uname() { echo Darwin; }
stat() { if [ "$scenario" = inactive ]; then echo other; else echo testA; fi; }
id() {
    case "$1:${2-}" in
        -u:) echo 501;;
        -un:) echo testA;;
        -G:testA) echo '20 80';;
        -G:testB) if [ "$scenario" = notadmin ]; then echo '20'; else echo '20 80'; fi;;
        *) return 9;;
    esac
}
dscl() {
    case "$*" in
        '. -read /Users/testA UniqueID') echo 'UniqueID: 501';;
        '. -read /Users/testA GeneratedUID')
            if [ "$scenario" = invalidguid ]; then echo 'GeneratedUID: bad'; return; fi
            echo 'GeneratedUID: A0000000-0000-4000-8000-0000000000AF';;
        '. -read /Users/testA AuthenticationAuthority') case "$scenario" in
            none|blocked) echo 'AuthenticationAuthority: ;ShadowHash; ;DisabledTags;SecureToken';;
            fresh|diskonly) echo 'AuthenticationAuthority: ;ShadowHash;';;
            *) echo 'AuthenticationAuthority: ;ShadowHash; ;SecureToken;';;
            esac;;
        '. -list /Users UniqueID') printf 'testA 501\ntestB 502\n';;
        *) return 9;;
    esac
}
diskutil() {
    [ "$*" = 'apfs listUsers /System/Volumes/Data' ] || return 9
    case "$scenario" in
      listfailed) return 1;;
      singular) echo 'Cryptographic user for disk4s6 (1 found)';;
      duplicate) echo 'Cryptographic users for disk4s6 (2 found)'
                 echo '+-- A0000000-0000-4000-8000-0000000000AF'
                 echo '    Type: Personal Recovery User';;
      fresh|empty) echo 'Cryptographic users for disk4s6 (0 found)'; return 0;;
      broken) echo 'Unknown result'; return 0;;
      truncated) echo 'Cryptographic users for disk4s6 (2 found)';;
      *) echo 'Cryptographic users for disk4s6 (1 found)';;
    esac
    case "$scenario" in
      otherguid) echo '+-- B0000000-0000-4000-8000-0000000000AF';;
      *) echo '+-- a0000000-0000-4000-8000-0000000000af';;
    esac
    if [ "$scenario" = recovery ]; then echo '    Type: Personal Recovery User'; else echo '    Type: Local Open Directory User'; fi
}
sysadminctl() {
    if [ "$1" = -secureTokenStatus ]; then
        result=DISABLED
        case "$2" in
          testB)
            case "$scenario" in
              fresh|none) ;;
              denied) return 1;;
              *) result=ENABLED;;
            esac;;
          testA)
            case "$scenario:$applied" in
                singular:yes|duplicate:yes|blocked:yes|diskonly:yes|ok:yes|already:*|partial:yes|invalidguid:yes|otherguid:yes|empty:yes|recovery:yes|listfailed:yes|broken:yes|truncated:yes) result=ENABLED;;
                wrongname:*) echo 'Secure token is ENABLED for user testAextra'; return;;
                conflict:*) echo 'Secure token is ENABLED for user testA';;
                unreadable:yes) return 1;;
                malformed:*) echo unsupported; return;;
            esac;;
          *) return 9;;
        esac
        echo "Secure token is $result for user $2" >&2
        return 0
    fi
    if [ "$*" != 'interactive -secureTokenOn testA -password -' ]; then
        echo 'Unexpected request' >&2
        exit 99
    fi
    echo 'native-call'
    applied=yes
    case "$scenario" in cancel|partial) return 1;; esac
    return 0
}
applied=no
"""


class Enrollment(unittest.TestCase):
    def exercise(self, name, code, calls, cli=('--grant-current',), tty=True):
        guard = '[ -t 0 ] && [ -t 1 ]'
        self.assertEqual(BODY.count(guard), 1)
        script = BODY.replace(guard, ':') if tty else BODY
        result = subprocess.run([str(SH), '--noprofile','--norc','--posix','-s','--', *cli],
                                input=(FAKE+'\nscenario='+name+'\n'+script).encode('utf8'),
                                capture_output=True, timeout=10)
        self.assertEqual(result.returncode, code, result.stderr+result.stdout)
        self.assertEqual(result.stdout.count(b'native-call'), calls, result.stderr+result.stdout)
        self.assertNotIn(b'testA', result.stdout+result.stderr)
        self.assertNotIn(b'testB', result.stdout+result.stderr)

        self.assertNotIn(b'0000-4000',result.stdout+result.stderr)
        self.assertNotIn(b"ShadowHash",result.stdout+result.stderr)
        if name=="none":
            self.assertIn("存在禁用标记".encode(),result.stdout)
        if name=="otherguid" or name=="recovery":
            self.assertIn("未匹配当前账户".encode(),result.stdout)
        if name=="empty":
            self.assertIn("未列出加密用户".encode(),result.stdout)
        if name in {"truncated","broken","invalidguid","listfailed"}:
            self.assertIn("无法核实".encode(),result.stdout)

    def test_no_false_success(self):
        for s in ("listfailed","invalidguid","otherguid","recovery","broken","truncated","empty"):
            with self.subTest(scenario=s):
                self.exercise(s,8,1)

    def test_native_flow(self):
        for name, rc, calls in [('ok',0,1),('none',4,0),('denied',3,0),('notadmin',4,0),
                                ('malformed',3,0),('inactive',2,0),('already',0,0),('cancel',6,1),
                                ('nochange',6,1),('unreadable',7,1),('partial',5,1)]:
            with self.subTest(name=name):
                self.exercise(name, rc, calls)

    def test_cross_check(self):
        for name, rc, calls in [('singular',0,1),('duplicate',8,1),('diskonly',8,1),
                                ('blocked',8,1),('fresh',9,0),('wrongname',3,0),('conflict',3,0)]:
            with self.subTest(name=name):
                self.exercise(name,rc,calls)

    def test_read_only_without_flag(self):
        self.exercise('ok',0,0,cli=())

    def test_no_tty(self):
        self.exercise('ok',2,0,tty=False)

    def test_no_target_override(self):
        self.exercise('ok',2,0,cli=('--grant-current','testB'))

if __name__ == '__main__':
    unittest.main(verbosity=2)
