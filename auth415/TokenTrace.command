#!/bin/bash
# Local-only status. No admin requests, account changes, temp files or network.
set -fu
export LC_ALL=C PATH=/usr/bin:/bin:/usr/sbin:/sbin
[ "$(uname -s)" = Darwin ] || { echo 'macOS only'; exit 2; }
me=$(id -un) || exit 2
case "$me" in ''|-*|*[!a-zA-Z0-9_.-]*) echo 'console=unknown'; exit 2;; esac
[ "$(stat -f '%Su' /dev/console 2>/dev/null)" = "$me" ] && [ "$(id -u)" -ge 500 ] || {
    echo 'console=other_or_unknown'; exit 2
}
data_match() {
    row=$(dscl . -read "/Users/$me" GeneratedUID 2>/dev/null) || { echo unknown; return; }
    case "$row" in "GeneratedUID: "*) guid=${row#GeneratedUID: };; *) echo unknown; return;; esac
    case "$guid" in *[!a-fA-F0-9-]*|'') echo unknown; return;; esac
    listing=$(diskutil apfs listUsers "$1" 2>/dev/null) || { echo unknown; return; }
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
same_view(){
    a=$(stat -f '%d:%i' "$1" 2>/dev/null) || { echo unknown; return; }
    b=$(stat -f '%d:%i' "/System/Volumes/Data$1" 2>/dev/null) || { echo unknown; return; }
    case "$a$b" in *[!0-9:]*) echo unknown; return;; esac
    if [ -z "$a" ] || [ -z "$b" ]; then echo unknown
    elif [ "$a" = "$b" ]; then echo same
    else echo different; fi
}
snapshot(){
admin=unknown
if groups=$(id -G "$me" 2>/dev/null); then
    case " $groups " in *" 80 "*) admin=yes;; *) admin=no;; esac
fi
token=unknown
if report=$(sysadminctl -secureTokenStatus "$me" 2>&1); then
    token=$(printf '%s\n' "$report" | awk -v me="$me" '
    {sub(/[. \t\r]+$/,"")}
    NF>=5 && $NF==me && $(NF-1)=="user" && $(NF-2)=="for" && $(NF-4)=="is" {
        if ($(NF-3)=="ENABLED") on++
        if ($(NF-3)=="DISABLED") off++
    }
    END{if(on==1&&!off) print "enabled";else if(off==1&&!on) print "disabled";else print "unknown"}')
fi
marker=unknown
if attr=$(dscl . -read "/Users/$me" AuthenticationAuthority 2>/dev/null); then
    case "$attr" in
        *";DisabledTags;SecureToken"*) marker=disabled;;
        *";SecureToken;"*) marker=present;;
        *";ShadowHash;"*) marker=local_only;;
    esac
fi
unset attr
printf 'admin=%s token=%s Data=%s marker=%s\n' "$admin" "$token" "$(data_match /System/Volumes/Data)" "$marker"
printf 'root_list=%s private_db=%s users=%s apps=%s library=%s\n' "$(data_match /)" "$(same_view /private/var/db)" "$(same_view /Users)" "$(same_view /Applications)" "$(same_view /Library)"
}
# A selected app is only inspected. The user initiates any launch or install.
target=
executable=
select_target(){
    selected=$(/usr/bin/osascript -e 'POSIX path of (choose file with prompt "选择正在测试的应用或安装包。取消可只查看系统授权。" of type {"com.apple.application-bundle", "com.apple.installer-package-archive", "com.apple.installer-package"})' 2>/dev/null) || return 0
    selected=${selected%/}
    case "$selected" in *[[:cntrl:]]*) return 0;; /*.app|/*.pkg) target=$selected;; *) return 0;; esac
    case "$target" in
        *.app)
            leaf=$(/usr/bin/plutil -extract CFBundleExecutable raw -o - "$target/Contents/Info.plist" 2>/dev/null) || return 0
            case "$leaf" in ''|*/*|*[[:cntrl:]]*) return 0;; esac
            executable="$target/Contents/MacOS/$leaf"
            ;;
    esac
}
running(){
    [ -n "$executable" ] || { echo untracked; return; }
    # Compare only executable names for the console UID. Do not inspect arguments.
    if value=$(
        set -o pipefail
        /bin/ps -ww -U "$me" -o comm= 2>/dev/null |
            UX_EXEC="$executable" awk '$0==ENVIRON["UX_EXEC"] {matchSeen=1} END{print matchSeen?"seen":"not_seen"}'
    ); then echo "$value"; else echo unknown; fi
}
wait_for_action(){
    pre=$(running)
    observed=$pre
    last=$pre
    ended=no
    if [ -n "$executable" ]; then
        while :; do
            IFS= read -r -t 1 answer && break
            # macOS Bash 3.2 can return 1 for a timed-out read.
            [ -t 0 ] || return 1
            last=$(running)
            if [ "$last" = seen ]; then observed=seen
            elif [ "$last" = not_seen ] && [ "$observed" = seen ]; then ended=yes; fi
        done
    else
        IFS= read -r answer || return 1
    fi
    [ -z "$answer" ] || return 1
    last=$(running)
    [ "$last" != seen ] || observed=seen
    if [ "$last" = not_seen ] && [ "$observed" = seen ]; then ended=yes; fi
    printf 'app_before=%s app_observed=%s app_not_seen_after_running=%s app_at_return=%s\n' "$pre" "$observed" "$ended" "$last"
}
# Decision counts are per line, not per operation. Require an exact path
# boundary for target evidence, never join unrelated activity by time alone.
observe(){
    label=$1; shift
    if summary=$(
        set -o pipefail
        /usr/bin/log show "$@" --info --debug --style compact --predicate 'process IN {"opendirectoryd","coreautha","coreauthd","authd","SecurityAgent","SecurityPrivacyExtension","syspolicyd","CoreServicesUIAgent","installd","system_installd","Installer"} OR (process == "kernel" AND eventMessage CONTAINS "UXToken ")' 2>/dev/null |
        UX_TARGET="$target" awk '
function clock_ok(){return $2 ~ /^[0-9][0-9]:[0-9][0-9]:[0-9][0-9]([.][0-9]+)?$/}
function event(v) {
    if (++events<=100) print "time=" $2, "event=" v
}
function exact_path(  p,i,left,right) {
    p=ENVIRON["UX_TARGET"]
    if (!length(p) || !(i=index($0,p))) return 0
    left=i==1?" ":substr($0,i-1,1)
    right=substr($0,i+length(p),1)
    return left ~ /[[:space:]"=(]/ && (right=="" || right ~ /[[:space:]",;)]/)
}
function note_error(v) {
    if (first=="") {first=v; firstTime=$2}
}
# format guard
/^[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9] / {
    visible++
    # Emit only clock and fixed classes. Never forward raw event text.
    if (clock_ok()) {
        if (/no auth methods available/) note_error("no_method")
        if (/ODErrorCredentialsMethodNotSupported|com[.]apple[.]OpenDirectory[[:space:]]+Code=5100([^0-9]|$)/) note_error("unsupported")
        if (/PasscodeRejected/) note_error("credential_rejected")
        if (/Failed creating first unlock record/) note_error("record_creation")
        if (/failed to add SEP credential to attributes/) note_error("attribute_write")
        if (/syspolicyd(\[|:|[[:space:]])/) {
            msg=tolower($0)
            positive=msg ~ /assessment[ :=]+(accepted|allowed|approved)([^[:alpha:]]|$)/
            negative=msg ~ /assessment[ :=]+(rejected|denied|blocked)([^[:alpha:]]|$)/
            if (positive && !negative) {
                pa++
                if (exact_path()) {ta++; event("target_policy_allowed")}
            } else if (negative && !positive) {
                pd++
                if (exact_path()) {td++; event("target_policy_denied"); note_error("target_policy_denied")}
            } else pu++
        }
        if (/(^|[[:space:]])(installd|system_installd|Installer)(\[|:|[[:space:]])/) {
            msg=tolower($0)
            good=msg ~ /(install|installation|operation)[ :=]+(succeeded|successful|success)([^[:alpha:]]|$)/
            bad=msg ~ /(install|installation|operation)[ :=]+(failed|failure|rejected)([^[:alpha:]]|$)/
            if (good && !bad) {
                installed++
                if (exact_path()) {ti++; event("target_install_succeeded")}
            } else if (bad && !good) {
                installFail++
                if (exact_path()) {tf++; event("target_install_failed"); note_error("target_install_failed")}
            } else iu++
        }
        if (/opendirectoryd(\[|:|[[:space:]])/) {
            if (/is eligible for SEP credential on auth: Is an admin/) event("od_admin_eligible")
            if (/is not eligible for SEP credential on auth/) event("od_not_eligible")
            if (/ODRecordVerifyPasswordWithOptions/) event("od_option_request")
            if (/only a SEP credential can be used/) event("od_requires_platform_credential")
            if (/no auth methods available/) event("od_no_usable_method")
            if (/not adding first user SEP credential/) event("od_first_not_added")
            if (/added first user SEP credential/) event("od_first_added")
            if (/Failed creating first unlock record/) event("disk_record_failed")
            if (/Created first unlock record/) event("disk_record_created")
            if (/failed to add SEP credential to attributes/) event("od_attribute_write_failed")
            if (/has an unlock record on disk but doesn.*have SecureToken AuthenticationAuthority/) event("record_without_marker")
            if (/Failed to get volume VEK state/) event("volume_query_failed")
        }
        if (/ODErrorCredentialsMethodNotSupported|com[.]apple[.]OpenDirectory[[:space:]]+Code=5100([^0-9]|$)/) event("od_method_unsupported")
        if (/com[.]apple[.]OpenDirectory[[:space:]]+Code=5000([^0-9]|$)/) event("od_validation_failed")
        if (/DeviceAdminAuthentication.*satisfied:[[:space:]]*1([^0-9]|$)/) event("admin_satisfied")
        if (/DeviceAdminAuthentication.*satisfied:[[:space:]]*0([^0-9]|$)/) event("admin_unsatisfied")
        if (/PasscodeRejected/) event("credential_rejected")
        if (/kernel(\[|:|[[:space:]])/ && /UXToken /) {
            for (i=1; i<=NF; i++)
                if ($i ~ /^(store|source|error|next|request|result)=[0-9]+$/) event($i)
        }
    }
    if (/opendirectoryd(\[|:|[[:space:]])/) {
        od++
        if (/ODRecordVerifyPasswordWithOptions/) options++
        if (/is not eligible for SEP credential on auth/) excluded++
        if (/has an unlock record on disk but doesn.*have SecureToken AuthenticationAuthority/) splitRecord++
        if (/Failed to get volume VEK state/) volumeError++
        if (/Post-authentication.*not adding first user SEP credential/) {
            skipped++
            if (/SEP credentials? exist/) existing++
            else if (/user is not elig/) ineligible++
            else if (/failed to add SEP credential to attributes/) attrs++
            else if (/failed to create credential/) create++
            else if (/install user/) install++
            else other++
        }
        if (/Post-authentication.*added first user SEP credential/) added++
        if (/Created first unlock record/) created++
        if (/Failed creating first unlock record/) failed++
        if (/is not a SecureToken user: no unlock record/) missingRecord++
        if (/is not a SecureToken user: no SecureToken auth authority/) missingMarker++
        if (/is not a SecureToken user: SecureToken is blocked/) blocked++
        if (/only a SEP credential can be used/) onlySep++
        if (/no auth methods available/) noMethod++
        if (/is eligible for SEP credential on auth: Is an admin/) eligible++
    }
    if (/DeviceAdminAuthentication/) {
        requests++
        if (/satisfied:[[:space:]]*1([^0-9]|$)/) satisfied++
    }
    if (/coreauth[ad](\[|:|[[:space:]])/ && /PasscodeRejected/) rejected++
    if (/syspolicyd(\[|:|[[:space:]])/) policy++
    if (/ODErrorCredentialsMethodNotSupported/ || /com[.]apple[.]OpenDirectory[[:space:]]+Code=5100([^0-9]|$)/) unsupported++
    if (/com[.]apple[.]OpenDirectory[[:space:]]+Code=5000([^0-9]|$)/) general++
}
END{
    if(events>100) print "event_lines_truncated=" events-100
    if(!visible) {print "logs=no_visible_rows";exit}
    if (first!="") print "first_window_error=" first, "at=" firstTime
    printf "policy_allow_lines=%d policy_deny_lines=%d policy_other_lines=%d\n",pa,pd,pu
    printf "install_success_lines=%d install_fail_lines=%d installer_other_lines=%d\n",installed,installFail,iu
    if (length(ENVIRON["UX_TARGET"])) {
        printf "target_policy=%s target_install=%s\n",ta&&td?"mixed":ta?"allow":td?"deny":"unknown",ti&&tf?"mixed":ti?"succeeded":tf?"failed":"unknown"
    }
    printf "logs=visible od_lines=%d admin_eligible=%d post_added=%d post_not_added=%d\n",od,eligible,added,skipped
    printf "exists=%d ineligible=%d attribute_failed=%d create_failed=%d install_path=%d other=%d\n",existing,ineligible,attrs,create,install,other
    printf "first_record_created=%d first_record_failed=%d missing_record=%d missing_marker=%d blocked=%d\n",created,failed,missingRecord,missingMarker,blocked
    printf "od_options=%d auth_ineligible=%d disk_only_marker=%d volume_state_error=%d\n",options,excluded,splitRecord,volumeError
    printf "admin_satisfied=%d passcode_rejected=%d policy_log_lines=%d\n",satisfied,rejected,policy
    printf "admin_markers=%d sep_only=%d no_method=%d OD5100_or_method_unsupported=%d OD5000=%d\n",requests,onlySep,noMethod,unsupported,general
}
'
    ); then
        printf 'window=%s %s\n' "$label" "$summary"
    else
        printf 'window=%s logs=unavailable\n' "$label"
    fi
}
echo 'UniXNU Token Trace · 仅在本机显示。事件是同一时间窗的线索，不代表同一请求。'
echo '只读检查。每项按日志行计数，零次表示没有看到该条日志。应用进程每秒采样一次，可能漏掉短暂运行。'
snapshot
# Limit history to this boot. Never silently mix in a previous trial.
boot=$(sysctl -n kern.boottime 2>/dev/null | awk -F "[=,]" 'NR==1 {gsub(/ /,"",$2); if ($2~/^[0-9]+$/) print $2}')
if [ -n "$boot" ] && since=$(date -r "$boot" '+%Y-%m-%d %H:%M:%S' 2>/dev/null); then
    observe login_recent --start "$since"
else
    echo 'window=login_recent logs=boot_time_unknown'
fi
if [ -t 0 ]; then
    printf '直接回车记录一次授权。输入 a 先选择应用或安装包。输入 q 退出。请勿在此输入密码。\n'
    IFS= read -r answer || exit 0
    case "$answer" in a) select_target;; '') :;; *) exit 0;; esac
    if [ -n "$target" ]; then echo '已选择目标。只在日志明确含有目标路径时计算目标结果。'
    else echo '只记录本时间窗的系统活动。'; fi
    start=$(date '+%Y-%m-%d %H:%M:%S') || exit 2
    printf '现在请操作一次。只在系统窗口验证，然后返回这里按回车。\n'
    wait_for_action || exit 0
    sleep 2
    observe action --start "$start"
    snapshot
fi
