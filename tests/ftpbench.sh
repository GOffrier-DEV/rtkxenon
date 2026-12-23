#!/bin/bash
# Transfer test against an FTP server on the console (Git Bash or Linux, needs curl).
# Usage: tests/ftpbench.sh <address> [user:password] [large file MB] [number of small files]
# Works in its own new folder on Hdd1: and removes exactly the files it created.
IP=${1:?address}; AUTH=${2:-xbox:xbox}; MB=${3:-64}; N=${4:-300}
DIR="rtkxenon-test-$$"; URL="ftp://$IP/Hdd1:/$DIR"; T=$(mktemp -d); FAIL=0
C() { curl -sS --connect-timeout 10 --max-time 180 --user "$AUTH" "$@"; }
rate() { awk -v b="$1" -v s="$2" 'BEGIN{printf "%6.1f Mbit/s (%.1f s)", b*8/s/1e6, s}'; }
bad() { echo "  FAILED: $*"; FAIL=1; }
now() { date +%s.%N; }
cleanup() {
    echo "cleaning up"
    { [ -n "$BIG" ] && echo "DELE /Hdd1:/$DIR/big.bin"; for i in $(seq 1 "$MADE"); do echo "DELE /Hdd1:/$DIR/s$i.bin"; done; echo "RMD /Hdd1:/$DIR"; } > "$T/del"
    args=(); while read -r l; do args+=(-Q "*$l"); done < "$T/del"
    C "${args[@]}" "ftp://$IP/" > /dev/null 2>&1
    if C "ftp://$IP/Hdd1:/" | grep -q "$DIR"; then bad "folder $DIR is still on the console"; else echo "  nothing left on the console"; fi
    rm -rf "$T"
}
MADE=0; trap cleanup EXIT
C -Q "MKD /Hdd1:/$DIR" "ftp://$IP/" > /dev/null || { bad "cannot create the folder"; exit 1; }

B=$((MB * 1048576)); head -c $B /dev/urandom > "$T/big.bin"; H=$(sha1sum < "$T/big.bin")
BIG=1; s=$(C -T "$T/big.bin" -w '%{time_total}' "$URL/big.bin") && echo "upload   1 x ${MB} MB:  $(rate $B "$s")" || bad "large upload"
s=$(C -o "$T/back.bin" -w '%{time_total}' "$URL/big.bin") && echo "download 1 x ${MB} MB:  $(rate $B "$s")" || bad "large download"
[ "$(sha1sum < "$T/back.bin")" = "$H" ] || bad "large file differs"

a=$(now); for i in 1 2 3 4; do C -o "$T/p$i.bin" "$URL/big.bin" & done; wait; b=$(now)
for i in 1 2 3 4; do [ "$(sha1sum < "$T/p$i.bin")" = "$H" ] || bad "parallel download $i differs"; done
echo "download 4 x ${MB} MB:  $(rate $((4 * B)) "$(awk "BEGIN{print $b-$a}")")"

mkdir "$T/s" "$T/r"; for i in $(seq 1 "$N"); do head -c $((i * 37 % 16000 + 1)) "$T/big.bin" > "$T/s/s$i.bin"; done
MADE=$N; a=$(now); (cd "$T/s" && C -T "s[1-$N].bin" "$URL/") || bad "small uploads"; b=$(now)
awk "BEGIN{printf \"upload   $N small files: %6.1f files/s\n\", $N/($b-$a)}"
a=$(now); (cd "$T/r" && C -o "s#1.bin" "$URL/s[1-$N].bin") || bad "small downloads"; b=$(now)
awk "BEGIN{printf \"download $N small files: %6.1f files/s\n\", $N/($b-$a)}"
diff -r "$T/s" "$T/r" > /dev/null && echo "all files identical" || bad "small files differ"
exit $FAIL
