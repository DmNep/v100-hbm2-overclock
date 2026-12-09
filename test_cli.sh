#!/bin/sh
# Runs v100-sim (the real program, fake cards, fake nvidia-smi).
set -u
cd "$(dirname "$0")"
A=0000:04:00.0
B=0000:06:00.0
rm -rf simroot
mkdir -p simroot/bin
for c in $A $B; do
    mkdir -p simroot/sys/$c
    echo 0x10de > simroot/sys/$c/vendor
    echo 0x1db1 > simroot/sys/$c/device
    printf 'A\0\0\0' > simroot/sys/$c/ndiv    # 'A' = 65, stock
    echo "40, 0, 0" > simroot/sys/$c/health
done
cat > simroot/bin/nvidia-smi <<'SMI'
#!/bin/sh
# usage: nvidia-smi -i BDF --query-gpu=... --format=...
case "$3" in
    *=uuid) case "$2" in *:04:*) echo GPU-aaaa-0004 ;; *) echo GPU-bbbb-0006 ;; esac ;;
    *) cat "simroot/sys/$2/health" ;;
esac
SMI
chmod +x simroot/bin/nvidia-smi
PATH="$PWD/simroot/bin:$PATH"

fails=0
ndiv() { od -An -tu4 simroot/sys/$1/ndiv | tr -d ' '; }
expect() { # name, actual, wanted
    if [ "$2" = "$3" ]; then echo "ok   $1"
    else echo "FAIL $1: got '$2', wanted '$3'"; fails=1; fi
}
run() { ./v100-sim "$@" > simroot/out 2>&1; echo $?; }
prof() { grep "$1" simroot/state/profiles | cut -d' ' -f2,3; }

expect "boost all, default" "$(run boost --test true --min-seconds 1)" 0
expect "card A at +9%" "$(ndiv $A)" 71
expect "card B at +9%" "$(ndiv $B)" 71
expect "profile A" "$(prof aaaa)" "71 ok"

expect "restore all" "$(run restore --all)" 0
expect "A back to stock" "$(ndiv $A)" 65
expect "apply" "$(run apply)" 0
expect "A applied" "$(ndiv $A)" 71

expect "above ceiling refused" "$(run boost --to 75 --test false)" 3
expect "A untouched" "$(ndiv $A)" 71
expect "higher with --max-ndiv" \
    "$(run boost --card $A --max-ndiv 73 --retest --test true --min-seconds 1)" 0
expect "A at 73" "$(ndiv $A)" 73
expect "B not touched" "$(ndiv $B)" 71

run restore --all > /dev/null
rm simroot/state/profiles
# Fails once card is at 68 or above: must settle on 67.
t='n=$(od -An -tu4 simroot/sys/$HBM_OC_BDF/ndiv | tr -d " "); test $n -lt 68'
expect "boost with a bad rung" "$(run boost --card $A --test "$t" --min-seconds 1)" 3
expect "A stepped back" "$(ndiv $A)" 67
expect "profile keeps good rung" "$(prof aaaa)" "67 ok"

./v100-sim guard --interval 1 > simroot/guard 2>&1 &
g=$!
sleep 2
echo "40, 0, 1" > simroot/sys/$A/health
sleep 4
kill $g; wait $g
expect "guard restored A" "$(ndiv $A)" 65
expect "guard marked profile" "$(prof aaaa)" "67 failed"
echo "40, 0, 0" > simroot/sys/$A/health
run apply > /dev/null
expect "apply skips failed card" "$(ndiv $A)" 65
expect "boost refuses failed card" "$(run boost --card $A --test true)" 3

[ $fails = 0 ] && echo "cli tests passed" || cat simroot/out simroot/guard
rm -rf simroot
exit $fails
