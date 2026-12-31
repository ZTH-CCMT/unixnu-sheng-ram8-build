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
printf 'admin=%s token=%s Data=%s\n' "$admin" "$token" "$(data_match /System/Volumes/Data)"
printf 'root_list=%s private_db=%s users=%s apps=%s library=%s\n' "$(data_match /)" "$(same_view /private/var/db)" "$(same_view /Users)" "$(same_view /Applications)" "$(same_view /Library)"
}
# Aggregate system-wide line counts only. Empty output means unavailable, not success.
observe(){
    label=$1; shift
    if summary=$(
        set -o pipefail
        /usr/bin/log show "$@" --info --debug --style compact --predicate 'process IN {"opendirectoryd","coreautha","coreauthd","authd","SecurityAgent","SecurityPrivacyExtension","syspolicyd","CoreServicesUIAgent"} OR (process == "kernel" AND eventMessage CONTAINS "UXToken ")' 2>/dev/null |
        awk '
function clock_ok(){return $2 ~ /^[0-9][0-9]:[0-9][0-9]:[0-9][0-9]([.][0-9]+)?$/}
function event(v) {
    if (++events<=100) print "time=" $2, "event=" v
}
# format guard
/^[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9] / {
    visible++
    # Emit only clock and fixed classes. Never forward raw event text.
    if (clock_ok()) {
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
echo '只读检查。仅显示分类计数。零次表示没有看到该条日志。'
snapshot
# Limit history to this boot. Never silently mix in a previous trial.
boot=$(sysctl -n kern.boottime 2>/dev/null | awk -F "[=,]" 'NR==1 {gsub(/ /,"",$2); if ($2~/^[0-9]+$/) print $2}')
if [ -n "$boot" ] && since=$(date -r "$boot" '+%Y-%m-%d %H:%M:%S' 2>/dev/null); then
    observe login_recent --start "$since"
else
    echo 'window=login_recent logs=boot_time_unknown'
fi
if [ -t 0 ]; then
    printf '要记录一次手动操作，请按回车。输入 q 退出。请勿在此输入密码。\n'
    IFS= read -r answer || exit 0
    [ -z "$answer" ] || exit 0
    start=$(date '+%Y-%m-%d %H:%M:%S') || exit 2
    printf '现在请操作一次。只在系统窗口验证，然后返回这里按回车。\n'
    IFS= read -r answer || exit 0
    [ -z "$answer" ] || exit 0
    sleep 2
    observe action --start "$start"
    snapshot
fi
