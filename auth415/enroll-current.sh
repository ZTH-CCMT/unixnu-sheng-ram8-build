#!/bin/sh
# Native enrolled-admin transfer. No password is read, stored or piped by the script.
set -fu
PATH=/usr/bin:/bin:/usr/sbin:/sbin
LC_ALL=C
export PATH LC_ALL

stop() { printf '%s\n' "$2"; exit "$1"; }
secure_state() {
    report=$(sysadminctl -secureTokenStatus "$1" 2>&1) || { echo unknown; return; }
    printf '%s\n' "$report" | awk -v me="$1" '
    {sub(/[. \t\r]+$/,"")}
    NF>=5 && $NF==me && $(NF-1)=="user" && $(NF-2)=="for" && $(NF-4)=="is" {
        if ($(NF-3)=="ENABLED") on++
        if ($(NF-3)=="DISABLED") off++
    }
    END{if(on==1&&!off) print "enabled";else if(off==1&&!on) print "disabled";else print "unknown"}'
}
admin() {
    groups=$(id -G "$1" 2>/dev/null) || return 2
    case " $groups " in *" 80 "*) return 0;; *) return 1;; esac
}
at_console() {
    [ "$(stat -f '%Su' /dev/console 2>/dev/null)" = "$me" ] &&
        [ "$(id -un)" = "$me" ] && [ "$(id -u)" = "$uid" ]
}

# Cross-check the console account only. Do not print names, GUIDs, directory
# attributes, raw logs, or mount information. Ignore unknown diskutil formats.
data_match() {
    row=$(dscl . -read "/Users/$me" GeneratedUID 2>/dev/null) || { echo unknown; return; }
    case "$row" in "GeneratedUID: "*) guid=${row#GeneratedUID: };; *) echo unknown; return;; esac
    case "$guid" in *[!a-fA-F0-9-]*|'') echo unknown; return;; esac
    listing=$(diskutil apfs listUsers /System/Volumes/Data 2>/dev/null) || { echo unknown; return; }
    printf '%s\n' "$guid" "$listing" | awk '
        function uuid(x, a) {
            return split(x,a,"-")==5 && length(a[1])==8 && length(a[2])==4 &&
                   length(a[3])==4 && length(a[4])==4 && length(a[5])==12 &&
                   x !~ /[^0-9a-fA-F-]/
        }
        NR==1 { key=toupper($0); next }
        /No [Cc]ryptographic [Uu]sers/ {empty=1}
        /^[Cc]ryptographic [Uu]sers? for .*\([0-9]+ found\)/ {
            line=$0; sub(/^.*\(/,"",line); expected=line+0; header++
        }
        /\+--/ {
            if(!header || length(current) || !uuid($NF) || listed[toupper($NF)]++) bad=1
            current=toupper($NF); count++; next
        }
        /Type:/ {
            if(!length(current)) bad=1
            if(current==key && /Type:[ \t]*Local Open Directory User[ \t]*$/) hit++
            types++; current=""
        }
        END {
            if(!uuid(key) || header>1 || (header && empty) || bad || count!=types || hit>1) print "unknown"
            else if((empty && !count && !expected) || (header && expected==0 && !count)) print "empty"
            else if(!header || count!=expected || empty) print "unknown"
            else if(hit==1) print "matched"
            else print "unmatched"
        }'
}
marker_state() {
    mark=未知
    if attr=$(dscl . -read "/Users/$me" AuthenticationAuthority 2>/dev/null); then
        case "$attr" in
            *";DisabledTags;SecureToken"*) mark=存在禁用标记;;
            *";SecureToken;"*) mark=存在令牌属性;;
            *";ShadowHash;"*) mark=存在本地密码记录;;
        esac
    fi
    printf '%s' "$mark"
}
registration() {
    mark=$2
    relation=$1
    case "$relation" in
        matched) record=有当前账户的本地用户记录;;
        unmatched) record=有记录但未匹配当前账户;;
        empty) record=未列出加密用户;;
        *) record=无法核实;;
    esac
    printf '%s' "账户：$mark。Data 卷：$record。"
}
registered() {
    match=$(data_match)
    marker=$(marker_state)
    details=$(registration "$match" "$marker")
    case "$match/$marker" in
        matched/存在令牌属性) stop 0 "$1 $details 请另测系统设置授权。";;
        *) stop 8 "$1 $details 两处未能核对，请勿重复申请。";;
    esac
}

mode=check
if [ "$#" -eq 1 ] && [ "$1" = --grant-current ]; then
    mode=grant
elif [ "$#" -ne 0 ]; then
    stop 2 '用法：/bin/sh ./enroll-current.sh [--grant-current]'
fi
[ "$(uname -s)" = Darwin ] || stop 2 '请在 macOS 系统里运行。'
uid=$(id -u) || stop 2 '不能确认当前用户。'
me=$(id -un) || stop 2 '不能确认当前用户。'
case "$uid" in ''|*[!0-9]*) stop 2 '无法确认 UID。';; esac
case "$me" in ''|-*|*[!a-zA-Z0-9_.-]*) stop 2 '当前账户短名超出支持范围。';; esac
[ "$uid" -ge 500 ] && at_console && admin "$me" || stop 2 '请从当前管理员的本机桌面运行，不要用 sudo。'
record=$(dscl . -read "/Users/$me" UniqueID 2>/dev/null) || stop 2 '本地账户不可用。'
[ "$record" = "UniqueID: $uid" ] || stop 2 '本机目录记录与当前桌面账户不一致。'
case "$(secure_state "$me")" in
    enabled) registered '系统报告已有 SecureToken。没有修改。';;
    disabled) ;;
    *) stop 3 '无法确认当前账户的令牌状态，没有修改。';;
esac

users=$(dscl . -list /Users UniqueID 2>/dev/null) || stop 3 '无法读取本地账户清单，没有修改。'
[ -n "$users" ] || stop 3 '账户清单为空，没有修改。'
candidate=; uncertain=0
while read -r other number rest; do
    case "$number" in ''|*[!0-9]*) continue;; esac
    [ "$number" -ge 500 ] && [ "$number" != "$uid" ] || continue
    case "$other" in ''|-*|*[!a-zA-Z0-9_.-]*) uncertain=1; continue;; esac
    admin "$other" </dev/null || { [ "$?" = 2 ] && uncertain=1; continue; }
    case "$(secure_state "$other" </dev/null)" in
        enabled) candidate=$other; break;;
        unknown) uncertain=1;;
    esac
done <<USERS
$users
USERS

if [ -z "$candidate" ]; then
    [ "$uncertain" = 0 ] || stop 3 '有管理员状态无法核实，没有修改。'
    match=$(data_match)
    marker=$(marker_state)
    details=$(registration "$match" "$marker")
    if [ "$match/$marker" = "empty/存在本地密码记录" ]; then
        stop 9 "首位管理员还没有登记。$details 当前没有其他管理员可转交。请在系统设置的用户与群组中通过系统界面建立本机账户，再登录该账户核对登记结果。"
    fi
    stop 4 "没有已持令牌的其他本地管理员。$details 未修改账户。"
fi
[ "$mode" = grant ] || stop 0 '存在已持令牌的其他管理员。只读检查完成。使用 --grant-current 才会向系统申请授权。'
[ -t 0 ] && [ -t 1 ] || stop 2 '授权需要本机交互式终端。'
at_console && admin "$me" && admin "$candidate" &&
    [ "$(secure_state "$me")" = disabled ] &&
    [ "$(secure_state "$candidate")" = enabled ] || stop 3 '会话或授权状态发生变化，没有发起授权。'
printf '%s\n' '请在 macOS 的系统提示中使用已持令牌的管理员授权。目标仅为当前桌面账户。'
rc=0
sysadminctl interactive -secureTokenOn "$me" -password - || rc=$?
after=$(secure_state "$me")
if [ "$after" = enabled ] && [ "$rc" = 0 ]; then
    registered '系统复查报告 SecureToken 已启用。'
fi
case "$after" in
    enabled) stop 5 '系统命令返回异常，但当前账户已显示启用。请单独核对授权，勿重复运行。';;
    disabled) stop 6 '当前账户仍为 DISABLED。未确认转交成功，保留原会话。';;
    *) stop 7 '授权后无法复查账户状态。保留会话并单独复查，勿重复运行。';;
esac
