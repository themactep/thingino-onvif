#!/bin/bash
# run.sh: run two independent ONVIF clients (agsh/onvif and onvif-go) against one server and
# compare their answers with an onvifcheck run of the same server, operation by operation
# (compare.py).
#
#   run.sh url URL   OUT ONVIFCHECK_OUT   any server's device service URL; ONVIF_USER and
#                                         ONVIF_PASS in the environment
#   run.sh host TREE OUT ONVIFCHECK_OUT   a host build of thingino-onvif, served by
#                                         tools/onvif_host.py in a private namespace
#                                         (unshare -rmn) with a fresh login
#
# ONVIFCHECK_OUT is the -o folder of an onvifcheck run of the same server, made just before so
# all three see the same build. OUT gets agsh.jsonl, onvif-go/ (its report and XML capture) and
# compare.md. Read-only on the server, apart from one pull-point subscription agsh-check.js
# opens and unsubscribes.
#
# Needs: node with the onvif npm package (1.1.1; AGSH_ONVIF or NODE_PATH if not installed
# beside agsh-check.js), onvif-go's onvif-diagnostics (1.3.0; ONVIF_GO_DIAG or PATH), and
# PYTHON (default python3) with onvifcheck's requirements. HOSTSET: extra onvif_host.py
# --set KEY=JSON words for the host mode.
set -u
H=$(cd "$(dirname "$0")" && pwd)
T=$(dirname "$H")
PY=${PYTHON:-python3}
OG=${ONVIF_GO_DIAG:-$(command -v onvif-diagnostics || echo onvif-diagnostics)}
mode=${1:-}
if [ $# -ne 4 ] || { [ "$mode" != url ] && [ "$mode" != host ]; }; then
	echo "usage: run.sh url URL|host TREE OUT ONVIFCHECK_OUT" >&2
	exit 2
fi
TGT=$2 OUT=$3 OC=$4
rm -rf "${OUT:?}"
mkdir -p "$OUT/onvif-go"
# the two clients, from inside whatever namespace the server lives in
clients() { # URL
	node "$H/agsh-check.js" "$1" "$OUT/agsh.jsonl"
	"$OG" -endpoint "$1" -username "$ONVIF_USER" -password "$ONVIF_PASS" -capture-xml -output "$OUT/onvif-go" >"$OUT/onvif-go.log" 2>&1
}
export -f clients
export H OG OUT
case $mode in
	url)
		: "${ONVIF_USER:?set ONVIF_USER and ONVIF_PASS}" "${ONVIF_PASS:?set ONVIF_PASS}"
		clients "$TGT"
		;;
	host)
		export ONVIF_USER=hosttest ONVIF_PASS
		ONVIF_PASS=$(openssl rand -hex 8)
		# HOSTSET is a list of --set KEY=JSON words: split on purpose
		# shellcheck disable=SC2086
		unshare -rmn "$PY" "$T/tools/onvif_host.py" --tree "$TGT" --ns --ptz --port 18080 ${HOSTSET:-} --run \
			bash -c 'clients http://192.0.2.1:18080/onvif/device_service'
		;;
esac
"$PY" "$H/compare.py" "$OC" "$OUT/agsh.jsonl" "$OUT/onvif-go" --md "$OUT/compare.md"
