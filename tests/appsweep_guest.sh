# Guest half of tests/test_x64_appsweep.py (app3b, wave 3b): runs as root in the test hook of an installed Debian 13
# ext4 system. The host prepends the run's settings (H= PHASE= BATCH= APPS= COMPONENTS= I386=) and serves the
# files it names under $H/files/. Two boots per batch:
#   PHASE=install  apt-get install every package of the batch through the host's caching proxy (one transaction, then
#                  per application to attribute a failure), installs pinned artifacts, records the versions, and sets
#                  the next boot to start Aurora (/nexus/desktop.args) - Xwayland is only found when Aurora starts.
#   PHASE=run      after the host signed in at the greeter: every application of the batch, as the desktop user in the
#                  Aurora session (WAYLAND_DISPLAY + Aurora's rootless X display): start it, wait for its window
#                  (`aurora-app ctl windows`), the host takes a screenshot, one real task (open/edit/save/render/
#                  play/build), the host closes the window with Alt+F4, the process must exit.
# Result lines: "SWEEP <app> PASS|CAVEAT|FAIL <detail>", logs "SWEEPLOG <app> ...", "SWEEP-INSTALL DONE" / "SWEEP DONE".
PATH=/usr/sbin:/usr/bin:/sbin:/bin:/usr/games; export PATH DEBIAN_FRONTEND=noninteractive
S=/tmp/sweep; O=$S/out
mkdir -p $S $O && chmod 1777 $S $O
say() { a=$1; v=$2; shift 2; echo "SWEEP $a $v $(echo "$*" | tr '\n' ' ' | cut -c1-600)"; }
note() { echo "SWEEPLOG $(echo "$*" | tr '\n' ' ' | cut -c1-500)"; }
event() { for i in 1 2 3 4 5; do wget -q -T 10 -t 1 -O /dev/null --post-data=x "$H/event/$1" && return 0; sleep 1; done; return 0; }
gate() { i=0; while ! wget -q -T 5 -t 1 -O /dev/null "$H/gate/$1" 2>/dev/null; do i=$((i + 1)); [ $i -gt ${2:-600} ] && return 1; sleep 1; done; return 0; }
up() { [ -f "$2" ] && wget -q -T 120 -t 1 -O /dev/null --post-file="$2" "$H/upload/$1" 2>/dev/null; return 0; }
fetch() { wget -q -T 600 -t 2 -O "$2" "$H/files/$1"; }
tailof() { tail -c ${2:-300} "$1" 2>/dev/null | tr '\n\r' '  ' | tr -cd '[:print:]'; }
alive() { [ -r /proc/$1/stat ] && [ "$(sed 's/.*) //' /proc/$1/stat 2>/dev/null | cut -c1)" != Z ]; }
X11ENV=
as_nexus() { setpriv --reuid=1000 --regid=1000 --init-groups env -i HOME=/home/nexus USER=nexus LOGNAME=nexus SHELL=/bin/bash \
    PATH=/usr/local/bin:/usr/bin:/bin:/usr/games XDG_RUNTIME_DIR=/run/user/1000 DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus \
    WAYLAND_DISPLAY=wayland-0 XDG_SESSION_TYPE=wayland XDG_CURRENT_DESKTOP=NexusOS XDG_DATA_DIRS=/usr/local/share:/usr/share LANG=C.UTF-8 \
    $X11ENV "$@"; }
# a backgrounded as_nexus runs in a root subshell: $! is that shell, not the program. sleeper OUT [any] starts the
# dbg.c sleeper as uid 1000; SP = the sleeper's own pid (it prints it), SB = the job to kill/wait.
sleeper() { : > "$1"; as_nexus sh -c "exec $S/leak sleep $2" > "$1" 2>&1 & SB=$!; SP=
    for i in 1 2 3 4 5 6 7 8 9 10; do SP=$(sed -n 's/^sleeping //p' "$1"); [ -n "$SP" ] && break; sleep 1; done; }
own() { chown -R 1000:1000 "$@" 2>/dev/null; }
newdir() { rm -rf "$1"; mkdir -p "$1"; own "$1"; }

# ---- windows -------------------------------------------------------------------------------------------------------
# win_wait ERE SECONDS: a window of the active session matches (`aurora-app ctl windows`: "window app=A title=T ...")
win_wait() { i=0; while [ $i -lt $2 ]; do
    /bin/aurora-app ctl windows > /tmp/sw-win.txt 2>/dev/null
    if grep -Eq "$1" /tmp/sw-win.txt; then grep -E "$1" /tmp/sw-win.txt | head -1 | cut -c1-200 > /tmp/sw-winline; return 0; fi
    [ -n "$GPID" ] && ! alive $GPID && [ -z "$KEEPWAIT" ] && return 2
    sleep 1; i=$((i + 1)); done; return 1; }
# gui_start APP ERE SECONDS CMD...: start CMD as the user in its own session, wait for its window, host screenshot
gui_start() { app=$1; pat=$2; secs=$3; shift 3; WIN=; GPID=
    as_nexus setsid "$@" > $S/$app.gui.log 2>&1 < /dev/null &
    GPID=$!; t0=$(date +%s)
    win_wait "$pat" "$secs"; r=$?
    WINSECS=$(( $(date +%s) - t0 ))
    if [ $r = 0 ]; then WIN=$(sed 's/ minimized=.*//' /tmp/sw-winline); event "shot-$app"; gate "shot-$app" 180; return 0; fi
    if [ $r = 2 ]; then WIN="exited before a window (log: $(tailof $S/$app.gui.log 400))"; else WIN="no window in ${secs}s (windows: $(grep -c '^window' /tmp/sw-win.txt); log: $(tailof $S/$app.gui.log 400))"; fi
    gui_kill; return 1; }
# GPID is the root subshell of the backgrounded as_nexus; the program is its child, leader of its own session (setsid):
# kill that session's process group, or a hung program outlives the test and starves the next ones
gui_kill() { [ -n "$GPID" ] || return 0; c=$(pgrep -P $GPID 2>/dev/null | head -1)
    [ -n "$c" ] && kill -TERM -- -$c 2>/dev/null; kill -TERM $GPID 2>/dev/null; sleep 2
    [ -n "$c" ] && kill -KILL -- -$c 2>/dev/null; kill -KILL $GPID 2>/dev/null; wait $GPID 2>/dev/null; GPID=; }
# gui_close APP: the host focuses the window and presses Alt+F4; the program must exit (CLOSED=yes|why not)
# (a dialog in front - a welcome or message window - takes the first Alt+F4, as for a user: up to 3 presses)
gui_close() { app=$1; [ -n "$GPID" ] || { CLOSED=none; return 1; }
    n=0; while [ $n -lt 3 ]; do n=$((n + 1))
        event "close-$app-$n"; gate "close-$app-$n" 120
        i=0; while alive $GPID && [ $i -lt ${2:-25} ]; do sleep 1; i=$((i + 1)); [ $i -ge 8 ] && [ $n -lt 3 ] && break; done
        alive $GPID || break
    done
    if alive $GPID; then CLOSED="no (running after $n Alt+F4)"; gui_kill; return 1; fi
    wait $GPID 2>/dev/null; [ $n = 1 ] && CLOSED=yes || CLOSED="yes ($n Alt+F4: a dialog first)"; kill -KILL -$GPID 2>/dev/null; GPID=; return 0; }
# keys APP: the host types the key script it has for APP into the focused window
keys() { event "keys-$1"; gate "keys-$1" 180; }
# verdict APP OK_TASK DETAIL: PASS when the window, the task and the close all worked
verdict() { app=$1; task=$2; shift 2
    if [ -z "$WIN" ] || echo "$WIN" | grep -q '^no window\|^exited'; then say $app FAIL "window: ${WIN:-none}; task: $task; $*"; return; fi
    case "$task" in ok*) ;; *) say $app FAIL "task: $task; window: $WIN (${WINSECS}s); $*"; return ;; esac
    case "$CLOSED" in yes*) ;; *) say $app CAVEAT "close: $CLOSED; window: $WIN (${WINSECS}s); task: $task; $*"; return ;; esac
    say $app PASS "window: $WIN (${WINSECS}s); task: $task; close: $CLOSED; $*"; }
png_wh() { od -An -tu1 -j16 -N8 "$1" 2>/dev/null | awk '{print $1*16777216+$2*65536+$3*256+$4 "x" $5*16777216+$6*65536+$7*256+$8}'; }
magic() { od -An -tx1 -N${2:-4} "$1" 2>/dev/null | tr -d ' \n'; }

# ---- install phase -------------------------------------------------------------------------------------------------
if [ "$PHASE" = install ]; then
    echo "Acquire::http::Proxy \"$H/\";" > /etc/apt/apt.conf.d/99sweep-proxy
    # the proxy's indices are frozen on purpose: their Valid-Until date (a week for security and updates) does not count
    echo 'APT::Keep-Downloaded-Packages "false"; Acquire::Retries "3"; Acquire::Check-Valid-Until "false";' > /etc/apt/apt.conf.d/99sweep-nokeep
    for f in /etc/apt/sources.list.d/google-chrome*; do [ -e "$f" ] && mv "$f" "/tmp/$(basename "$f").aside"; done
    [ -n "$COMPONENTS" ] && sed -i "s/^Components: main\$/Components: $COMPONENTS/" /etc/apt/sources.list.d/debian.sources
    [ -n "$I386" ] && dpkg --add-architecture i386
    fetch pkgs.txt $S/pkgs.txt
    t0=$(date +%s); apt-get update > $S/apt-update.log 2>&1; rc=$?
    echo "SWEEPAPT update rc=$rc seconds=$(( $(date +%s) - t0 )) $(grep -c '^Err' $S/apt-update.log) errors $([ $rc = 0 ] || tailof $S/apt-update.log 300)"
    ALL=$(cut -d' ' -f2- $S/pkgs.txt | tr '\n' ' ')
    t0=$(date +%s); apt-get install -y --no-install-recommends $ALL > $S/apt-install.log 2>&1; rc=$?
    echo "SWEEPAPT install rc=$rc seconds=$(( $(date +%s) - t0 )) $(tailof $S/apt-install.log 200)"
    if [ $rc != 0 ]; then   # attribute the failure: one application at a time
        while read app pkgs; do
            apt-get install -y --no-install-recommends $pkgs > $S/apt-$app.log 2>&1 || echo "SWEEPAPT app $app rc=$? $(tailof $S/apt-$app.log 300)"
        done < $S/pkgs.txt
    fi
    up apt-install.log $S/apt-install.log
    # pinned artifacts (Debian packages from vendors, AppImages): artifacts.txt lines "NAME KIND DEST"
    if fetch artifacts.txt $S/artifacts.txt 2>/dev/null && [ -s $S/artifacts.txt ]; then
        while read name kind dest; do
            fetch "$name" "$S/$name" || { echo "SWEEPAPT artifact $name fetch failed"; continue; }
            case "$kind" in
                deb) apt-get install -y --no-install-recommends "$S/$name" > $S/art-$name.log 2>&1; echo "SWEEPAPT artifact $name deb rc=$? $(tailof $S/art-$name.log 160)"; rm -f "$S/$name" ;;
                file) mkdir -p "$(dirname "$dest")"; mv "$S/$name" "$dest"; chmod 755 "$dest"; chown 1000:1000 "$dest"; echo "SWEEPAPT artifact $name file $(stat -c %s "$dest")" ;;
            esac
        done < $S/artifacts.txt
    fi
    if fetch install-extra.sh $S/install-extra.sh 2>/dev/null && [ -s $S/install-extra.sh ]; then . $S/install-extra.sh; fi   # (sourced: it uses fetch/up/tailof)
    dpkg-query -W -f '${Package} ${Version} ${Architecture} ${Installed-Size}\n' > $S/dpkg.txt; up dpkg.txt $S/dpkg.txt
    echo "SWEEPAPT df $(df -k / | tail -1 | tr -s ' ')"
    apt-get clean
    for f in /tmp/google-chrome*.aside; do [ -e "$f" ] && mv "$f" "/etc/apt/sources.list.d/$(basename "$f" .aside)"; done
    rm -f /etc/apt/apt.conf.d/99sweep-proxy /etc/apt/apt.conf.d/99sweep-nokeep
    printf -- '--aurora\n/usr/lib/nexus/tests/svctest-wait\n' > /nexus/desktop.args
    # no idle lock in the test session (Aurora locks after 300 s without input: the windows are then hidden behind it)
    mkdir -p /home/nexus/.aurora && { grep -v '^lock_after=\|^lock_on_sleep=' /home/nexus/.aurora/login.conf 2>/dev/null; printf 'lock_after=0\nlock_on_sleep=0\n'; } > /tmp/login.conf.new
    mv /tmp/login.conf.new /home/nexus/.aurora/login.conf && chown -R 1000:1000 /home/nexus/.aurora && chmod 600 /home/nexus/.aurora/login.conf
    sync
    echo "SWEEP-INSTALL DONE"
    exit 0
fi

# ---- run phase -----------------------------------------------------------------------------------------------------
for f in sample.png sample.svg sample.pdf sample.wav msg.eml leak.c dbg.c note.txt; do fetch $f $S/$f; done
chmod 644 $S/*.* 2>/dev/null; own $S
event ready
gate login 1800 || { echo "SWEEP-ERROR no login"; exit 1; }
i=0; while [ ! -s /run/user/1000/aurora-x11.env ] && [ $i -lt 40 ]; do sleep 1; i=$((i + 1)); done
[ -s /run/user/1000/aurora-x11.env ] && X11ENV=$(grep -E '^(DISPLAY|XAUTHORITY)=' /run/user/1000/aurora-x11.env | tr '\n' ' ')
note "x11 env [$X11ENV] $(/bin/aurora-app ctl x11 2>&1 | head -1)"
note "session $(/bin/aurora-app ctl windows 2>&1 | tail -1)"

app_foot() { newdir $O/foot
    gui_start foot 'app=foot ' 40 foot -e sh -c 'echo FOOT-OK $(tput cols)x$(tput lines) > /tmp/sweep/out/foot/foot.txt; exec sleep 120'
    sleep 1; t=$(cat $O/foot/foot.txt 2>/dev/null); gui_close foot
    case "$t" in FOOT-OK*) verdict foot "ok: shell in foot printed '$t'" ;; *) verdict foot "no output from the shell ($t)" ;; esac; }
app_xterm() { newdir $O/xterm
    gui_start xterm 'app=xterm |title=xterm' 40 xterm -e sh -c 'echo XTERM-OK $(tput cols)x$(tput lines) > /tmp/sweep/out/xterm/xterm.txt; exec sleep 120'
    sleep 1; t=$(cat $O/xterm/xterm.txt 2>/dev/null); gui_close xterm
    case "$t" in XTERM-OK*) verdict xterm "ok: X11 terminal ran its shell: '$t'" ;; *) verdict xterm "no output ($t)" ;; esac; }
app_htop() {
    gui_start htop 'app=foot ' 40 foot -e htop -d 10
    if [ -n "$GPID" ]; then
        sleep 2; alive $GPID && t=ok || t="htop exited early: $(tailof $S/htop.gui.log)"
        keys htop   # the host presses F10: htop quits, foot with it
        i=0; while alive $GPID && [ $i -lt 15 ]; do sleep 1; i=$((i + 1)); done
        if alive $GPID; then CLOSED="no (still running ${i}s after F10)"; gui_kill; else CLOSED=yes; wait $GPID 2>/dev/null; GPID=; fi
    fi
    [ "${t:-}" = ok ] && t="ok: process list in foot (screenshot); F10 quits it"
    verdict htop "${t:-not started}"; }
app_mousepad() { cp $S/note.txt $O/note.txt; own $O/note.txt
    gui_start mousepad 'app=[^ ]*[Mm]ousepad|title=note\.txt' 60 mousepad $O/note.txt
    [ -n "$GPID" ] && { sleep 2; keys mousepad; sleep 2; }
    t=$(cat $O/note.txt); gui_close mousepad
    if echo "$t" | grep -q 'edited by the app sweep'; then verdict mousepad "ok: typed + Ctrl+S saved the file" "$(echo $t | cut -c1-80)"; else verdict mousepad "edit not saved: $(echo $t | cut -c1-80)"; fi; }
app_thunar() { newdir $O/thunar; cp $S/sample.png $S/note.txt $O/thunar/; own $O/thunar
    gui_start thunar 'app=[^ ]*[Tt]hunar|title=thunar' 60 thunar $O/thunar
    t=ok; gui_close thunar; verdict thunar "ok: folder opened (screenshot)"; }
app_fileroller() { newdir $O/fr
    as_nexus timeout 120 file-roller --add-to=$O/fr/arch.zip $S/note.txt $S/sample.svg > $S/fr-add.log 2>&1; r1=$?
    l=$(unzip -l $O/fr/arch.zip 2>/dev/null | grep -c 'note.txt\|sample.svg')
    mkdir -p $O/fr/x && own $O/fr/x
    as_nexus timeout 120 file-roller --extract-to=$O/fr/x $O/fr/arch.zip > $S/fr-x.log 2>&1; r2=$?
    cmp -s $S/note.txt $O/fr/x/note.txt && x=same || x=differs
    gui_start fileroller 'app=[^ ]*[Ff]ile-?[Rr]oller|title=arch\.zip' 60 file-roller $O/fr/arch.zip
    gui_close fileroller
    if [ $r1 = 0 ] && [ "$l" = 2 ] && [ $x = same ]; then verdict fileroller "ok: --add-to made a zip with 2 entries, --extract-to gave the same bytes"
    else verdict fileroller "add rc=$r1 entries=$l extract rc=$r2 $x $(tailof $S/fr-add.log 200)"; fi; }
app_keepassxc() { newdir $O/kp; db=$O/kp/sweep.kdbx
    printf 'sweep-pass\nsweep-pass\n' | as_nexus timeout 60 keepassxc-cli db-create -p $db > $S/kp.log 2>&1; r1=$?
    printf 'sweep-pass\nentry-secret\n' | as_nexus timeout 60 keepassxc-cli add -u alice -p $db sweep-entry >> $S/kp.log 2>&1; r2=$?
    s=$(printf 'sweep-pass\n' | as_nexus timeout 60 keepassxc-cli show -s -a Password $db sweep-entry 2>>$S/kp.log | tail -1)
    gui_start keepassxc 'app=[^ ]*[Kk]ee[Pp]ass|title=.*KeePassXC' 60 keepassxc $db
    gui_close keepassxc
    if [ $r1 = 0 ] && [ $r2 = 0 ] && [ "$s" = entry-secret ]; then verdict keepassxc "ok: keepassxc-cli created a database, added and read back an entry; GUI shows the unlock view"
    else verdict keepassxc "cli create=$r1 add=$r2 show=[$s] $(tailof $S/kp.log 250)"; fi; }
app_transmission() { rm -rf /home/nexus/.config/transmission
    gui_start transmission 'app=[^ ]*[Tt]ransmission|title=Transmission' 60 transmission-gtk
    sleep 3; gui_close transmission
    if [ -s /home/nexus/.config/transmission/settings.json ]; then verdict transmission "ok: started, wrote settings.json ($(grep -c . /home/nexus/.config/transmission/settings.json) lines)"; else verdict transmission "ok: started (no settings.json yet)"; fi; }
app_filezilla() {
    gui_start filezilla 'app=[^ ]*[Ff]ile[Zz]illa|title=FileZilla' 60 filezilla
    sleep 2; gui_close filezilla; verdict filezilla "ok: main window (site manager UI)"; }
app_evince() { newdir $O/evince
    as_nexus timeout 60 evince-thumbnailer -s 200 file://$S/sample.pdf $O/evince/thumb.png > $S/ev-thumb.log 2>&1; r=$?; up evince-thumb.png $O/evince/thumb.png
    gui_start evince 'app=[^ ]*[Ee]vince|title=.*(sample|NexusOS sweep)' 60 evince $S/sample.pdf
    gui_close evince
    if [ $r = 0 ] && [ "$(magic $O/evince/thumb.png)" = 89504e47 ]; then verdict evince "ok: PDF rendered (thumbnailer $(png_wh $O/evince/thumb.png), window)"; else verdict evince "thumbnailer rc=$r $(tailof $S/ev-thumb.log)"; fi; }
LO="-env:UserInstallation=file:///tmp/sweep/lo-profile"
app_writer() { newdir $O/writer
    printf 'Hello from LibreOffice Writer on NexusOS.\nSecond paragraph.\n' > $S/doc.txt; own $S/doc.txt
    as_nexus timeout 300 soffice $LO --headless --convert-to odt --outdir $O/writer $S/doc.txt > $S/writer-cli.log 2>&1; r1=$?
    as_nexus timeout 300 soffice $LO --headless --convert-to pdf --outdir $O/writer $O/writer/doc.odt >> $S/writer-cli.log 2>&1; r2=$?
    up writer.odt $O/writer/doc.odt; up writer.pdf $O/writer/doc.pdf
    unzip -p $O/writer/doc.odt content.xml 2>/dev/null | grep -q 'Second paragraph' && odt=ok || odt=bad
    pdf=$(head -c 5 $O/writer/doc.pdf 2>/dev/null)
    gui_start writer 'title=doc(\.odt)? .*LibreOffice' 180 soffice $LO --nologo --writer $O/writer/doc.odt
    gui_close writer 40
    if [ $odt = ok ] && [ "$pdf" = %PDF- ]; then verdict writer "ok: txt->odt (text inside) and odt->pdf converted headless; document window" ; else verdict writer "odt rc=$r1 $odt pdf rc=$r2 [$pdf] $(tailof $S/writer-cli.log 250)"; fi; }
app_calc() { newdir $O/calc
    printf '12\n30\n=A1*A2+1\n' > $S/data.csv; own $S/data.csv
    as_nexus timeout 300 soffice $LO --headless --infilter=CSV:44,34,76,1,,0,false,true,false,false,false,-1,true --convert-to ods --outdir $O/calc $S/data.csv > $S/calc-cli.log 2>&1; r1=$?
    as_nexus timeout 300 soffice $LO --headless --convert-to csv --outdir $O/calc/csv $O/calc/data.ods >> $S/calc-cli.log 2>&1; r2=$?
    up calc.ods $O/calc/data.ods
    v=$(tail -1 $O/calc/csv/data.csv 2>/dev/null | tr -d '\r"')
    gui_start calc 'title=data(\.ods)? .*LibreOffice' 180 soffice $LO --nologo --calc $O/calc/data.ods
    gui_close calc 40
    if [ "$v" = 361 ]; then verdict calc "ok: CSV with =A1*A2+1 -> ods -> csv gives 361; spreadsheet window"; else verdict calc "formula result [$v] rc=$r1/$r2 $(tailof $S/calc-cli.log 250)"; fi; }
app_thunderbird() { newdir $S/tb
    printf 'user_pref("mail.provider.suppress_dialog_on_startup", true);\nuser_pref("mailnews.start_page.enabled", false);\nuser_pref("app.update.enabled", false);\nuser_pref("datareporting.policy.dataSubmissionEnabled", false);\nuser_pref("toolkit.telemetry.reportingpolicy.firstRun", false);\nuser_pref("mail.shell.checkDefaultClient", false);\nuser_pref("mail.rights.version", 1);\n' > $S/tb/user.js; own $S/tb
    gui_start thunderbird 'title=.*(Sweep test message|Thunderbird)' 150 thunderbird --no-remote --profile $S/tb $S/msg.eml
    t=$(/bin/aurora-app ctl windows | grep -c 'Sweep test message')
    gui_close thunderbird 40
    if [ "$t" -ge 1 ]; then verdict thunderbird "ok: offline profile, the .eml message opened in its own window"; else verdict thunderbird "ok: started with an offline profile (message window not seen)"; fi; }
app_gimp() { newdir $O/gimp
    GC=$(command -v gimp-console-3.0 || command -v gimp-console || echo gimp-console)
    as_nexus timeout 400 $GC -i -n --batch-interpreter=python-fu-eval -b "import gi; gi.require_version('Gimp', '3.0'); from gi.repository import Gimp, Gio; img = Gimp.file_load(Gimp.RunMode.NONINTERACTIVE, Gio.File.new_for_path('/tmp/sweep/sample.png')); img.scale(160, 120); Gimp.file_save(Gimp.RunMode.NONINTERACTIVE, img, Gio.File.new_for_path('/tmp/sweep/out/gimp/gimp.jpg'), None)" --quit > $S/gimp-cli.log 2>&1; r=$?
    up gimp.jpg $O/gimp/gimp.jpg
    gui_start gimp 'title=\[sample\]' 240 gimp $S/sample.png
    gui_close gimp 40
    if [ "$(magic $O/gimp/gimp.jpg 2)" = ffd8 ]; then verdict gimp "ok: python-fu batch loaded the PNG, scaled it, saved JPEG; image window"; else verdict gimp "batch rc=$r $(tailof $S/gimp-cli.log 300)"; fi; }
app_inkscape() { newdir $O/ink
    as_nexus timeout 300 inkscape $S/sample.svg --export-type=png --export-filename=$O/ink/ink.png -w 200 > $S/ink-cli.log 2>&1; r=$?
    up inkscape.png $O/ink/ink.png
    gui_start inkscape 'app=[^ ]*[Ii]nkscape|title=.*sample\.svg' 240 inkscape $S/sample.svg
    gui_close inkscape 40
    if [ "$(png_wh $O/ink/ink.png)" = 200x150 ]; then verdict inkscape "ok: SVG exported to a 200x150 PNG; drawing window"; else verdict inkscape "export rc=$r size=$(png_wh $O/ink/ink.png) $(tailof $S/ink-cli.log 300)"; fi; }
app_krita() { newdir $O/krita
    as_nexus timeout 400 krita --nosplash $S/sample.png --export --export-filename $O/krita/krita.jpg > $S/krita-cli.log 2>&1; r=$?
    up krita.jpg $O/krita/krita.jpg
    gui_start krita 'app=[^ ]*krita|title=.*(sample|Krita)' 300 krita --nosplash $S/sample.png
    sleep 5; event "shot-krita-2"; gate "shot-krita-2" 120
    gui_close krita 40
    if [ "$(magic $O/krita/krita.jpg 2)" = ffd8 ]; then verdict krita "ok: --export PNG->JPEG; image window"; else verdict krita "export rc=$r $(tailof $S/krita-cli.log 300)"; fi; }
app_blender() { newdir $O/blender
    as_nexus timeout 600 blender -b --factory-startup --python-expr "import bpy
s = bpy.context.scene; s.render.engine = 'CYCLES'; s.cycles.device = 'CPU'; s.cycles.samples = 8; s.cycles.use_denoising = False   # Debian's Blender has no OpenImageDenoise
s.render.resolution_x = 160; s.render.resolution_y = 120; s.render.resolution_percentage = 100
s.render.image_settings.file_format = 'PNG'; s.render.filepath = '/tmp/sweep/out/blender/blender.png'
bpy.ops.render.render(write_still=True)" > $S/blender-cli.log 2>&1; r=$?
    up blender.png $O/blender/blender.png
    gui_start blender 'app=[^ ]*blender|title=.*Blender' 300 blender --factory-startup
    sleep 8; event "shot-blender-2"; gate "shot-blender-2" 120
    gui_close blender 40
    if [ "$(png_wh $O/blender/blender.png)" = 160x120 ]; then verdict blender "ok: Cycles CPU render of the default scene 160x120 ($(grep -o 'Time: [0-9:.]*' $S/blender-cli.log | tail -1)); UI window" "$(grep -m1 -o 'Blender [0-9.]*' $S/blender-cli.log)"; else verdict blender "render rc=$r $(tailof $S/blender-cli.log 300)"; fi; }
app_darktable() { newdir $O/dt; newdir $S/dtconf
    as_nexus timeout 300 darktable-cli $S/sample.png $O/dt/dt.jpg --core --configdir $S/dtconf > $S/dt-cli.log 2>&1; r=$?
    up darktable.jpg $O/dt/dt.jpg
    gui_start darktable 'app=[^ ]*darktable|title=.*darktable' 240 darktable --configdir $S/dtconf $S/sample.png
    gui_close darktable 40
    if [ "$(magic $O/dt/dt.jpg 2)" = ffd8 ]; then verdict darktable "ok: darktable-cli developed the PNG to JPEG; darkroom window"; else verdict darktable "cli rc=$r $(tailof $S/dt-cli.log 300)"; fi; }
media_file() { [ -s $S/test.webm ] && return 0
    as_nexus timeout 300 ffmpeg -hide_banner -loglevel error -f lavfi -i testsrc2=duration=6:size=640x360:rate=25 -f lavfi -i sine=frequency=440:duration=6 -c:v libvpx -b:v 600k -c:a libopus -shortest $S/test.webm > $S/ffmpeg.log 2>&1
    note "ffmpeg made test.webm rc=$? $(stat -c %s $S/test.webm 2>/dev/null) bytes $(tailof $S/ffmpeg.log 200)"; }
app_mpv() { media_file
    event "audio-begin-mpv"
    gui_start mpv 'app=mpv |title=.*test\.webm' 60 mpv --no-config --force-window=yes --keep-open=yes --loop-file=1 $S/test.webm
    sleep 6; event "audio-end-mpv"
    gui_close mpv
    verdict mpv "ok: WebM (VP8+Opus) played in a window" "$(grep -m2 -E 'AO:|VO:' $S/mpv.gui.log | tr '\n' ' ')"; }
app_vlc() { media_file; rm -rf /home/nexus/.config/vlc
    event "audio-begin-vlc"
    gui_start vlc 'app=[^ ]*vlc|title=.*(VLC|test\.webm)' 90 vlc --no-qt-privacy-ask --no-video-title-show $S/test.webm
    sleep 6; event "audio-end-vlc"
    gui_close vlc
    verdict vlc "ok: WebM played in the Qt interface"; }
app_audacity() { newdir $O/aud; newdir /home/nexus/.config/audacity
    printf '[ModuleSettings]\nmod-script-pipe=1\n[Module]\nmod-script-pipe=1\n[GUI]\nShowSplashScreen=0\n[Version]\nMajor=3\n' > /home/nexus/.config/audacity/audacity.cfg; own /home/nexus/.config/audacity
    gui_start audacity 'app=[^ ]*[Aa]udacity|title=.*(sample|Audacity)' 120 audacity $S/sample.wav
    t="no script pipe"; P=/tmp/audacity_script_pipe
    i=0; while [ ! -p $P.to.1000 ] && [ $i -lt 15 ]; do sleep 1; i=$((i + 1)); done
    if [ -p $P.to.1000 ]; then
        aud() { printf '%s\n' "$1" > $P.to.1000; timeout 30 sed '/^$/q' $P.from.1000 > /tmp/aud.out; grep -q 'BatchCommand finished: OK' /tmp/aud.out; }
        event "audio-begin-audacity"
        aud 'Select: Start=0 End=2' && aud 'Play:' && sleep 3 && aud 'Stop:' && aud 'Record2ndChoice:' && sleep 3 && aud 'Stop:' && aud 'SelectAll:' && aud "Export2: Filename=$O/aud/rec.wav NumChannels=1" && t=ok
        event "audio-end-audacity"
        [ "$t" = ok ] && t="ok: played the WAV, recorded 3 s from the capture device, exported $(stat -c %s $O/aud/rec.wav 2>/dev/null) bytes" || t="script: $(tailof /tmp/aud.out 200)"
    fi
    up audacity.wav $O/aud/rec.wav
    gui_close audacity 40; verdict audacity "$t"; }
app_firefox() { newdir $S/ff
    printf 'user_pref("browser.shell.checkDefaultBrowser", false);\nuser_pref("datareporting.policy.dataSubmissionEnabled", false);\nuser_pref("browser.aboutwelcome.enabled", false);\nuser_pref("trailhead.firstrun.didSeeAboutWelcome", true);\nuser_pref("browser.startup.homepage_override.mstone", "ignore");\n' > $S/ff/user.js; own $S/ff
    gui_start firefox 'app=firefox|title=.*(browser check|Firefox)' 120 firefox-esr --no-remote --profile $S/ff "$H/files/browser.html"
    gate browser-done 150 && b=$(wget -q -O - "$H/files/browser-result.txt") || b="no result posted"
    gui_close firefox 40
    case "$b" in ok*) verdict firefox "$b" ;; *) verdict firefox "page: $b" ;; esac; }
app_chromium() { newdir $S/chr
    gui_start chromium 'app=chromium|title=.*(browser check|Chromium)' 120 chromium --user-data-dir=$S/chr --no-first-run --no-default-browser-check --password-store=basic "$H/files/browser.html"
    gate browser-done 150 && b=$(wget -q -O - "$H/files/browser-result.txt") || b="no result posted"
    gui_close chromium 40
    case "$b" in ok*) verdict chromium "$b" ;; *) verdict chromium "page: $b" ;; esac; }
# OBS Studio: a PipeWire screen capture through desk3's ScreenCast portal (its share dialog: the host presses Tab, Enter),
# recording from the start (--startrecording) for 10 s, Alt+F4 stops it; the MKV is checked with ffprobe
app_obs() { C=/home/nexus/.config/obs-studio; rm -rf $C /home/nexus/Videos; mkdir -p $C/basic/profiles/Sweep $C/basic/scenes /home/nexus/Videos
    printf '[General]\nFirstRun=false\nLastVersion=503447552\n[Basic]\nProfile=Sweep\nProfileDir=Sweep\nSceneCollection=Sweep\nSceneCollectionFile=Sweep\n[BasicWindow]\nWarnBeforeStoppingRecord=false\nWarnBeforeStoppingStream=false\nSysTrayEnabled=false\n' > $C/global.ini
    printf '[General]\nName=Sweep\n[Output]\nMode=Simple\n[SimpleOutput]\nFilePath=/home/nexus/Videos\nRecFormat2=mkv\nRecQuality=Small\nRecEncoder=x264\n[Video]\nBaseCX=1920\nBaseCY=1080\nOutputCX=960\nOutputCY=540\nFPSType=0\nFPSCommon=30\n' > $C/basic/profiles/Sweep/basic.ini
    printf '{"name":"Sweep","current_scene":"Scene","current_program_scene":"Scene","scene_order":[{"name":"Scene"}],"sources":[{"id":"scene","versioned_id":"scene","name":"Scene","settings":{"items":[{"name":"Screen","visible":true,"pos":{"x":0.0,"y":0.0},"scale":{"x":1.0,"y":1.0},"rot":0.0,"align":5,"bounds_type":0,"id":1}],"id_counter":1}},{"id":"pipewire-screen-capture-source","versioned_id":"pipewire-screen-capture-source","name":"Screen","settings":{}}]}\n' > $C/basic/scenes/Sweep.json
    own $C /home/nexus/Videos
    pw=$(pgrep -u nexus -x pipewire >/dev/null && echo up || echo down); portal=$(pgrep -f xdg-desktop-portal-aurora >/dev/null && echo up || echo down)
    gui_start obs 'app=com\.obsproject\.Studio|title=OBS ' 120 obs --disable-shutdown-check --disable-updater --startrecording
    share=no
    if [ -n "$GPID" ]; then
        KEEPWAIT=1; win_wait 'app=nexus\.screenshare|title=.*[Ss]har' 60 && { share=yes; sleep 2; keys obs; }; KEEPWAIT=
        sleep 10; event "shot-obs-2"; gate "shot-obs-2" 120
        gui_close obs 40
    fi
    f=$(ls -t /home/nexus/Videos/*.mkv 2>/dev/null | head -1)
    info=$(ffprobe -v error -count_frames -select_streams v:0 -show_entries stream=width,height,nb_read_frames -of csv=p=0 "$f" 2>&1 | head -1)
    frames=$(echo "$info" | cut -d, -f3); [ -n "$f" ] && up obs.mkv "$f"
    if [ -n "$f" ] && [ "${frames:-0}" -gt 10 ] 2>/dev/null; then verdict obs "ok: recorded $(stat -c %s "$f") bytes MKV, video $info (w,h,frames); share dialog: $share; pipewire $pw, portal $portal"
    else verdict obs "no usable recording [$f] [$info]; share dialog: $share; pipewire $pw, portal $portal; $(tailof $S/obs.gui.log 300)"; fi; }
cli_only() { WIN="(command line)"; WINSECS=0; CLOSED=yes; }
app_gcc() { newdir $S/sq; cli_only
    fetch sqlite.tar.gz $S/sq/sqlite.tar.gz && own $S/sq/sqlite.tar.gz
    t0=$(date +%s)
    as_nexus sh -c 'cd /tmp/sweep/sq && tar xzf sqlite.tar.gz && cd sqlite-* && ./configure --prefix=/tmp/sweep/sq/inst > ../configure.log 2>&1 && make -j2 > ../make.log 2>&1 && make install > ../install.log 2>&1' ; r=$?
    secs=$(( $(date +%s) - t0 ))
    v=$(as_nexus /tmp/sweep/sq/inst/bin/sqlite3 :memory: 'create table t(x); insert into t values (6),(7); select sqlite_version(), (select x from t where x=6)*(select x from t where x=7);' 2>&1)
    case "$v" in 3.*\|42) verdict gcc "ok: SQLite $(echo $v | cut -d'|' -f1) built from source with gcc+make in ${secs}s, its shell computes 42" "$(gcc --version | head -1)" ;;
        *) verdict gcc "build rc=$r after ${secs}s: [$v] $(tailof $S/sq/make.log 300) $(tailof $S/sq/configure.log 200)" ;; esac; }
app_python() { rm -rf $S/venv; cli_only
    t0=$(date +%s)
    as_nexus python3 -m venv $S/venv > $S/py.log 2>&1 && as_nexus $S/venv/bin/pip install --disable-pip-version-check --trusted-host 10.0.2.2 --index-url $H/pypi/simple/ numpy pandas >> $S/py.log 2>&1; r=$?
    v=$(as_nexus $S/venv/bin/python -c 'import numpy as np, pandas as pd; df = pd.DataFrame({"a": np.arange(10), "b": np.linspace(0, 1, 10)}); print("PY-OK", np.__version__, pd.__version__, int(df.a.sum()), round(float(np.linalg.det(np.array([[2., 1.], [1., 3.]]))), 3))' 2>&1 | tail -1)
    case "$v" in PY-OK*45\ 5.0) verdict python "ok: venv + pip install numpy pandas ($(( $(date +%s) - t0 ))s); $v" ;; *) verdict python "pip rc=$r: [$v] $(tailof $S/py.log 300)" ;; esac; }
app_node() { newdir $S/node; cli_only
    printf '{"name":"sweep","version":"1.0.0","private":true,"dependencies":{"chalk":"^4.1.2"}}\n' > $S/node/package.json; own $S/node
    as_nexus sh -c "cd $S/node && npm install --registry $H/npm/ --no-audit --no-fund --no-update-notifier" > $S/npm.log 2>&1; r=$?
    v=$(as_nexus sh -c "cd $S/node && node -e 'const c = require(\"chalk\"); console.log(\"NODE-OK\", process.version, typeof c.red, Object.keys(require(\"./package-lock.json\").packages).length)'" 2>&1 | tail -1)
    case "$v" in NODE-OK*function*) verdict node "ok: npm install from a registry (chalk + deps), node runs it: $v" ;; *) verdict node "npm rc=$r: [$v] $(tailof $S/npm.log 300)" ;; esac; }
app_rust() { newdir $S/rs; cli_only
    as_nexus sh -c 'cd /tmp/sweep/rs && mkdir -p calc/src app/src && printf "[workspace]\nmembers = [\"calc\", \"app\"]\nresolver = \"2\"\n" > Cargo.toml &&
printf "[package]\nname = \"calc\"\nversion = \"0.1.0\"\nedition = \"2021\"\n" > calc/Cargo.toml &&
printf "pub fn fib(n: u64) -> u64 { if n < 2 { n } else { fib(n - 1) + fib(n - 2) } }\n#[cfg(test)]\nmod t { #[test] fn f() { assert_eq!(super::fib(20), 6765); } }\n" > calc/src/lib.rs &&
printf "[package]\nname = \"app\"\nversion = \"0.1.0\"\nedition = \"2021\"\n[dependencies]\ncalc = { path = \"../calc\" }\n" > app/Cargo.toml &&
printf "use std::thread;\nfn main() { let h: Vec<_> = (20..24).map(|n| thread::spawn(move || calc::fib(n))).collect(); let v: Vec<u64> = h.into_iter().map(|h| h.join().unwrap()).collect(); println!(\"RUST-OK {:?}\", v); }\n" > app/src/main.rs &&
CARGO_HOME=/tmp/sweep/rs/.cargo cargo build --offline --release > build.log 2>&1 && CARGO_HOME=/tmp/sweep/rs/.cargo cargo test --offline -q > test.log 2>&1' ; r=$?
    v=$(as_nexus /tmp/sweep/rs/target/release/app 2>&1)
    case "$v" in "RUST-OK [6765, 10946, 17711, 28657]") verdict rust "ok: cargo workspace (lib + bin crates) built --release, tests pass, threads run: $v" "$(rustc --version)" ;; *) verdict rust "cargo rc=$r [$v] $(tailof $S/rs/build.log 300) $(tailof $S/rs/test.log 200)" ;; esac; }
app_go() { newdir $S/go; cli_only
    as_nexus sh -c 'cd /tmp/sweep/go && mkdir -p calc && printf "module example.com/sweep\n\ngo 1.21\n" > go.mod &&
printf "package calc\n\nfunc Fib(n int) int {\n\tif n < 2 {\n\t\treturn n\n\t}\n\treturn Fib(n-1) + Fib(n-2)\n}\n" > calc/calc.go &&
printf "package calc\n\nimport \"testing\"\n\nfunc TestFib(t *testing.T) {\n\tif Fib(20) != 6765 {\n\t\tt.Fatal(Fib(20))\n\t}\n}\n" > calc/calc_test.go &&
printf "package main\n\nimport (\n\t\"fmt\"\n\t\"sync\"\n\n\t\"example.com/sweep/calc\"\n)\n\nfunc main() {\n\tvar wg sync.WaitGroup\n\tr := make([]int, 4)\n\tfor i := range r {\n\t\twg.Add(1)\n\t\tgo func(i int) { defer wg.Done(); r[i] = calc.Fib(20 + i) }(i)\n\t}\n\twg.Wait()\n\tfmt.Println(\"GO-OK\", r)\n}\n" > main.go &&
export GOTOOLCHAIN=local GOPROXY=off GOFLAGS=-mod=mod GOCACHE=/tmp/sweep/go/.cache GOPATH=/tmp/sweep/go/.gopath && go build -o sweep . > build.log 2>&1 && go test ./... > test.log 2>&1'; r=$?
    v=$(as_nexus /tmp/sweep/go/sweep 2>&1)
    case "$v" in "GO-OK [6765 10946 17711 28657]") verdict go "ok: module with a package built, go test passes, goroutines run: $v" "$(go version)" ;; *) verdict go "go rc=$r [$v] $(tailof $S/go/build.log 300) $(tailof $S/go/test.log 200)" ;; esac; }
app_java() { newdir $S/java
    cat > $S/java/Sweep.java <<'JAVA'
import javax.swing.*;
import java.awt.*;
import java.nio.file.*;
public class Sweep {
    public static void main(String[] a) throws Exception {
        SwingUtilities.invokeAndWait(() -> {
            JFrame f = new JFrame("NexusOS Swing check");
            JPanel p = new JPanel(new BorderLayout());
            p.add(new JLabel("Hello from Swing on NexusOS", SwingConstants.CENTER), BorderLayout.CENTER);
            p.add(new JButton("OK"), BorderLayout.SOUTH);
            f.setContentPane(p); f.setSize(420, 200); f.setDefaultCloseOperation(JFrame.EXIT_ON_CLOSE); f.setVisible(true);
            try { Files.writeString(Path.of("/tmp/sweep/java/opened.txt"), "JAVA-OK " + System.getProperty("java.version") + " " + Toolkit.getDefaultToolkit().getClass().getSimpleName()); } catch (Exception e) { }
        });
    }
}
JAVA
    own $S/java
    as_nexus sh -c 'cd /tmp/sweep/java && javac Sweep.java' > $S/javac.log 2>&1; r=$?
    gui_start java 'title=NexusOS Swing check' 120 java -cp $S/java Sweep
    t=$(cat $S/java/opened.txt 2>/dev/null)
    gui_close java 30
    case "$t" in JAVA-OK*) verdict java "ok: javac + a Swing window ($t)" "$(java -version 2>&1 | head -1)" ;; *) verdict java "javac rc=$r [$t] $(tailof $S/javac.log 200) $(tailof $S/java.gui.log 300)" ;; esac; }
app_git() { newdir $S/git; cli_only
    fetch sweep-ca.crt /usr/local/share/ca-certificates/sweep-ca.crt && update-ca-certificates > /dev/null 2>&1
    as_nexus sh -c "cd $S/git && git clone -q $GITURL clone > clone.log 2>&1 && cd clone && git log --oneline | wc -l > ../n.txt && git config user.email a@example.com && git config user.name Sweep && echo change >> README && git commit -qam change && git log --oneline | wc -l >> ../n.txt"; r=$?
    n=$(tr '\n' ' ' < $S/git/n.txt 2>/dev/null)
    if [ $r = 0 ] && grep -q 'sweep repository' $S/git/clone/README 2>/dev/null; then verdict git "ok: git clone over HTTPS (TLS, CA added with update-ca-certificates), commits before/after a local commit: $n" "$(git --version)"; else verdict git "clone rc=$r [$n] $(tailof $S/git/clone.log 300)"; fi; }
debug_prog() { [ -x $S/leak ] && return 0; cp $S/dbg.c $S/dbgsrc.c; own $S/dbgsrc.c; as_nexus gcc -g -O0 -pthread -o $S/leak $S/dbgsrc.c > $S/leak-cc.log 2>&1; }
# gdb: break/run/bt/print/finish/next/step, a threaded program, attach to a running process (Yama: it allowed it with
# PR_SET_PTRACER_ANY; one that did not is refused for the same user)
app_gdb() { debug_prog; cli_only; G="timeout 180 gdb -q -batch -nx"
    as_nexus $G -ex 'break leaky' -ex run -ex bt -ex 'print n' -ex finish -ex next -ex step -ex 'print x' -ex continue $S/leak > $S/gdb1.out 2>&1
    a=ok; for want in 'Breakpoint 1, leaky (n=64)' '#1 .* main' '^\$1 = 64' 'Value returned is' 'square (x=7)' '^\$[0-9]* = 7$' 'exited normally'; do grep -q "$want" $S/gdb1.out || { a="missing [$want]"; break; }; done
    as_nexus $G -ex 'break worker' -ex 'run threads' -ex 'info threads' -ex delete -ex continue $S/leak > $S/gdb2.out 2>&1
    b=ok; for want in 'New Thread' 'Breakpoint 1, worker' 'threads done' 'exited normally'; do grep -q "$want" $S/gdb2.out || { b="missing [$want]"; break; }; done
    n=$(grep -c '^[* ] *[0-9]* *Thread ' $S/gdb2.out); [ "$n" -ge 2 ] || b="info threads listed $n"
    sleeper $S/sleep1.out any
    as_nexus $G -p $SP -ex bt -ex 'info registers rip' -ex detach > $S/gdb3.out 2>&1
    c=ok; for want in '^#0 ' 'in main' '^rip ' 'detached]'; do grep -q "$want" $S/gdb3.out || { c="missing [$want]"; break; }; done
    alive $SP || c="the process died after detach"; kill $SP $SB 2>/dev/null; wait $SB 2>/dev/null
    sleeper $S/sleep2.out
    as_nexus $G -p $SP -ex detach > $S/gdb4.out 2>&1; kill $SP $SB 2>/dev/null; wait $SB 2>/dev/null
    grep -q 'Operation not permitted' $S/gdb4.out && d=refused || d="NOT refused: $(tailof $S/gdb4.out 150)"
    for f in 1 2 3 4; do up gdb$f.out $S/gdb$f.out; done
    if [ "$a$b$c" = okokok ] && [ "$d" = refused ]; then verdict gdb "ok: break/run/bt/print/finish/next/step ($(grep -c . $S/gdb1.out) lines); threads ($n listed); attach + bt + detach; a non-permitting process refused (Yama)" "$(gdb --version | head -1)"
    else verdict gdb "session [$a] threads [$b] attach [$c] yama [$d] $(tailof $S/gdb1.out 200)"; fi; }
# strace: -f on a forking program, -e trace=file, -p attach (SEIZE + INTERRUPT), -c summary
app_strace() { debug_prog; cli_only
    as_nexus timeout 120 strace -f -o $S/st1.out $S/leak fork > $S/st1.stdout 2>&1; r1=$?
    kids=$(grep 'openat(AT_FDCWD, "/etc/hostname"' $S/st1.out | cut -d' ' -f1 | sort -u | wc -l); exits=$(grep -c '+++ exited with 0 +++' $S/st1.out)
    grep -q 'clone3\?(\|fork(' $S/st1.out && cl=1 || cl=0
    a=ok; [ $r1 = 0 ] && [ "$kids" -ge 3 ] && [ "$exits" -ge 4 ] && [ $cl = 1 ] || a="rc=$r1 children=$kids exits=$exits clone=$cl"
    as_nexus timeout 60 strace -e trace=file -o $S/st2.out cat /etc/hostname > /dev/null 2>&1; r2=$?
    b=ok; { [ $r2 = 0 ] && grep -q '^execve(' $S/st2.out && grep -q 'openat(AT_FDCWD, "/etc/hostname"' $S/st2.out && ! grep -q '^read(\|^write(\|^mmap(' $S/st2.out; } || b="rc=$r2 $(tailof $S/st2.out 150)"
    sleeper $S/sleep3.out any
    as_nexus timeout -s INT 4 strace -p $SP -o $S/st3.out > $S/st3.err 2>&1
    c=ok; grep -q 'nanosleep' $S/st3.out || c="no syscalls seen: $(tailof $S/st3.err 150) $(tailof $S/st3.out 150)"
    alive $SP || c="$c; the process died"; kill $SP $SB 2>/dev/null; wait $SB 2>/dev/null
    as_nexus timeout 60 strace -c -o $S/st4.out $S/leak > /dev/null 2>&1
    d=ok; grep -q 'total' $S/st4.out || d="no summary"
    for f in 1 2 3 4; do up st$f.out $S/st$f.out; done
    if [ "$a$b$c$d" = okokokok ]; then verdict strace "ok: -f follows 3 forked children ($(wc -l < $S/st1.out) lines), -e trace=file filters, -p attaches to a sleeper, -c summary" "$(strace -V | head -1)"
    else verdict strace "-f [$a] file [$b] attach [$c] summary [$d]"; fi; }
app_valgrind() { debug_prog; cli_only
    as_nexus timeout 300 valgrind --leak-check=full --error-exitcode=3 $S/leak > $S/vg.out 2>&1; r=$?
    if grep -q 'definitely lost: 64 bytes in 1 blocks' $S/vg.out && [ $r = 3 ]; then verdict valgrind "ok: memcheck reports the 64-byte leak (exit 3)" "$(valgrind --version)"; else verdict valgrind "rc=$r $(tailof $S/vg.out 400)"; fi; }
app_vscode() { newdir $S/vsc; newdir $S/project; printf 'print("hello")\n' > $S/project/hello.py; own $S/project
    v=$(as_nexus timeout 60 code --version 2>&1 | head -1)
    gui_start vscode 'app=[^ ]*([Cc]ode|vscode)|title=.*Visual Studio Code' 150 code --wait --user-data-dir $S/vsc --extensions-dir $S/vsc/ext --disable-workspace-trust $S/project
    sleep 5; event "shot-vscode-2"; gate "shot-vscode-2" 120
    gui_close vscode 40
    case "$v" in [0-9]*) verdict vscode "ok: code --version $v; project folder window" ;; *) verdict vscode "code --version: [$v]" ;; esac; }
app_supertuxkart() {
    gui_start supertuxkart 'app=[^ ]*[Ss]uper[Tt]ux[Kk]art|title=SuperTuxKart' 240 supertuxkart
    sleep 25; event "shot-supertuxkart-2"; gate "shot-supertuxkart-2" 120
    gui_close supertuxkart 40
    verdict supertuxkart "ok: game window (GL through Mesa)" "$(grep -m1 -i 'GL_RENDERER\|OpenGL renderer\|renderer' $S/supertuxkart.gui.log | cut -c1-120)"; }
app_openttd() {
    gui_start openttd 'app=[^ ]*openttd|title=OpenTTD' 120 openttd -m null -s null
    sleep 10; event "shot-openttd-2"; gate "shot-openttd-2" 120
    gui_close openttd 30
    verdict openttd "ok: SDL2 2D game window (intro game running)"; }

app_diag() { cli_only; newdir $S/diag   # an investigation script from the host (--diag), sourced as root
    fetch diag.sh $S/diag.sh && . $S/diag.sh > $S/diag.out 2>&1; r=$?
    for f in $S/diag/*; do [ -f "$f" ] && up "diag-$(basename $f)" "$f"; done
    verdict diag "ok: diag script rc=$r ($(wc -l < $S/diag.out) lines)" "$(tailof $S/diag.out 300)"; }
mounts_left() { grep -c '/\.mount_' /proc/mounts 2>/dev/null; }
app_fpfirefox() {
    gui_start fpfirefox 'app=org\.mozilla\.firefox|title=.*(browser check|Firefox)' 240 flatpak run org.mozilla.firefox --new-instance "$H/files/browser.html"
    gate browser-done 180 && b=$(wget -q -O - "$H/files/browser-result.txt") || b="no result posted"
    gui_close fpfirefox 40
    case "$b" in ok*) verdict fpfirefox "$b" "$(flatpak info --system org.mozilla.firefox 2>/dev/null | grep -m1 Version)" ;; *) verdict fpfirefox "page: $b $(tailof $S/fpfirefox.gui.log 300)" ;; esac; }
app_fpghdesktop() {
    gui_start fpghdesktop 'app=[^ ]*([Gg]it[Hh]ub|shiftey)|title=GitHub Desktop' 240 flatpak run io.github.shiftey.Desktop
    sleep 6; event "shot-fpghdesktop-2"; gate "shot-fpghdesktop-2" 120
    gui_close fpghdesktop 40
    verdict fpghdesktop "ok: Electron app in the Flatpak sandbox, welcome window (no account)" "$(flatpak info --system io.github.shiftey.Desktop 2>/dev/null | grep -m1 Version)"; }
app_aikrita() { A=/home/nexus/Applications/krita.AppImage; newdir $O/aik
    as_nexus timeout 400 $A --nosplash $S/sample.png --export --export-filename $O/aik/k.jpg > $S/aik-cli.log 2>&1; r=$?
    up aikrita.jpg $O/aik/k.jpg
    gui_start aikrita 'app=[^ ]*krita|title=.*(sample|Krita)' 300 $A --nosplash $S/sample.png
    gui_close aikrita 40; sleep 2; m=$(mounts_left)
    if [ "$(magic $O/aik/k.jpg 2)" = ffd8 ]; then verdict aikrita "ok: AppImage (FUSE) --export PNG->JPEG; image window; squashfs mounts left after exit: $m"; else verdict aikrita "export rc=$r $(tailof $S/aik-cli.log 300)"; fi; }
app_aiinkscape() { A=/home/nexus/Applications/inkscape.AppImage; newdir $O/aii
    as_nexus timeout 300 $A $S/sample.svg --export-type=png --export-filename=$O/aii/i.png -w 200 > $S/aii-cli.log 2>&1; r=$?
    up aiinkscape.png $O/aii/i.png
    gui_start aiinkscape 'app=[^ ]*[Ii]nkscape|title=.*sample\.svg' 300 $A $S/sample.svg
    gui_close aiinkscape 40; sleep 2; m=$(mounts_left)
    if [ "$(png_wh $O/aii/i.png)" = 200x150 ]; then verdict aiinkscape "ok: AppImage (FUSE) exported the SVG to PNG; drawing window; squashfs mounts left: $m"; else verdict aiinkscape "export rc=$r size=$(png_wh $O/aii/i.png) $(tailof $S/aii-cli.log 300)"; fi; }
app_steam() { cli_only; D=/home/nexus/.steam/debian-installation
    # the Debian launcher's own first-run steps with its pinned tarball (no zenity question): bootstrap into ~/.steam
    fetch steam.tar.gz $S/steam.tar.gz && chmod 644 $S/steam.tar.gz
    as_nexus sh -c "mkdir -p $D/deb-installer && tar -C $D/deb-installer -zxf $S/steam.tar.gz steam-launcher/bootstraplinux_ubuntu12_32.tar.xz && tar -C $D -xf $D/deb-installer/steam-launcher/bootstraplinux_ubuntu12_32.tar.xz && echo 1.0.0.83 > $D/deb-installer/version" > $S/steam-prep.log 2>&1
    cls=$(magic $D/ubuntu12_32/steam 5); i386=$(dpkg --print-foreign-architectures | tr '\n' ' ')
    as_nexus sh -c '/lib/ld-linux.so.2 --version' > $S/ld32.log 2>&1; ld32=$?
    as_nexus timeout 180 steam > $S/steam.log 2>&1; r=$?
    up steam.log $S/steam.log
    detail="client ubuntu12_32/steam ELF header $cls (EI_CLASS 01 = 32-bit); foreign archs [$i386]; i386 ld.so rc=$ld32 ($(tailof $S/ld32.log 120)); steam rc=$r: $(grep -a -i 'exec format\|cannot execute\|error\|32-bit\|not found' $S/steam.log | head -4 | tr '\n' ' ' | cut -c1-300)"
    if [ $r = 0 ] && ! grep -aqi 'exec format\|cannot execute' $S/steam.log; then verdict steam "ok: steam ran" "$detail"; else verdict steam "fails: $detail"; fi; }

for app in $APPS; do
    note "$app begin $(date +%s)"
    GPID=; WIN=; CLOSED=none; WINSECS=0
    if command -v app_$app > /dev/null 2>&1; then app_$app; else say $app FAIL "no task defined"; fi
    gui_kill
    note "$app end $(date +%s)"
done
for f in $S/*.log $S/*.out $S/*/*.log; do [ -s "$f" ] && [ $(stat -c %s "$f") -lt 2000000 ] && up "$(basename $f)" "$f"; done   # every task log (gui, cli, apt)
event done
echo "SWEEP DONE"
