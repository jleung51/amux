#!/usr/bin/env bash
# M0 exit criteria: drive an ACP agent through an approval, and a raw terminal
# agent through input and output, while the daemon is killed with SIGKILL and
# restarted. Neither agent may be lost, and nothing may be answered twice.
set -euo pipefail

AMUX=$1
FAKE_AGENT=$2

WORK=$(mktemp -d)
export XDG_RUNTIME_DIR=$WORK/run XDG_STATE_HOME=$WORK/state
export FAKE_AGENT_LOG=$WORK/fake-agent.log
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"

fail() { echo "FAIL: $*" >&2; echo "--- daemon log" >&2; cat "$XDG_STATE_HOME/amux/daemon.log" >&2 || true; exit 1; }
cleanup() {
  "$AMUX" kill "${ACP_ID:-none}" >/dev/null 2>&1 || true
  "$AMUX" kill "${RAW_ID:-none}" >/dev/null 2>&1 || true
  sleep 0.3
  "$AMUX" daemon stop >/dev/null 2>&1 || true
  # Kill every process (shims and agents) started for this test's directory.
  for p in /proc/[0-9]*; do
    grep -qsF "$WORK" "$p/environ" 2>/dev/null && kill -9 "${p#/proc/}" 2>/dev/null
  done
  rm -rf "$WORK"
}
trap cleanup EXIT

# Captures output first: with pipefail, `amux logs | grep -q` races SIGPIPE.
logs_have() { local out; out=$("$AMUX" logs "$1"); grep -q -- "$2" <<<"$out"; }
json_field() { python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
daemon_pid() { "$AMUX" daemon status | json_field 'd["pid"]'; }
crash_daemon() {
  local pid
  pid=$(daemon_pid)
  kill -9 "$pid"
  while kill -0 "$pid" 2>/dev/null; do sleep 0.05; done
  "$AMUX" daemon start >/dev/null
  [ "$(daemon_pid)" != "$pid" ] || fail "daemon did not restart"
}

"$AMUX" daemon start >/dev/null

echo "== ACP agent: approval survives a daemon crash"
ACP_ID=$("$AMUX" new --title fake "please ask permission" -- "$FAKE_AGENT")
"$AMUX" wait "$ACP_ID" --state awaiting_approval --timeout 20 || fail "no permission request"
SEQ=$("$AMUX" inbox --json | json_field 'd[0]["seq"]')
CHILD=$("$AMUX" ls --json | json_field "[a for a in d if a['id']=='$ACP_ID'][0]['child_pid']")

crash_daemon
kill -0 "$CHILD" || fail "ACP agent died with the daemon"
"$AMUX" wait "$ACP_ID" --state awaiting_approval --timeout 10 || fail "pending approval lost across restart"
[ "$("$AMUX" inbox --json | json_field 'len(d)')" = 1 ] || fail "inbox changed across restart"

"$AMUX" approve "$SEQ"
"$AMUX" wait "$ACP_ID" --state idle --timeout 20 || fail "turn did not finish after approval"
logs_have "$ACP_ID" "approved: allow" || fail "agent did not receive the approval"

crash_daemon
"$AMUX" send "$ACP_ID" "second turn"
"$AMUX" wait "$ACP_ID" --state idle --timeout 20 || fail "second turn did not finish"
logs_have "$ACP_ID" "Working on: second turn" || fail "second turn output missing"
ANSWERS=$(grep -c '"id":"perm-1"' "$FAKE_AGENT_LOG" || true)
[ "$ANSWERS" = 1 ] || fail "permission answered $ANSWERS times"
INITS=$(grep -c '"method":"initialize"' "$FAKE_AGENT_LOG" || true)
[ "$INITS" = 1 ] || fail "agent initialized $INITS times"

echo "== Raw agent: terminal state survives a daemon crash"
RAW_ID=$("$AMUX" new --raw -- sh -c 'while read -r l; do echo "got:$l"; done')
printf 'first\n' | "$AMUX" attach "$RAW_ID" >/dev/null
for _ in $(seq 50); do logs_have "$RAW_ID" "got:first" && break; sleep 0.1; done
logs_have "$RAW_ID" "got:first" || fail "raw agent output missing"

crash_daemon
logs_have "$RAW_ID" "got:first" || fail "screen not rebuilt after restart"
printf 'second\n' | "$AMUX" attach "$RAW_ID" >/dev/null
for _ in $(seq 50); do logs_have "$RAW_ID" "got:second" && break; sleep 0.1; done
logs_have "$RAW_ID" "got:second" || fail "raw agent unreachable after restart"

echo "== Exit is recorded"
"$AMUX" send "$ACP_ID" "please exit"
"$AMUX" wait "$ACP_ID" --state exited --timeout 20 || fail "ACP agent exit not recorded"
"$AMUX" kill "$RAW_ID"
"$AMUX" wait "$RAW_ID" --state failed --timeout 20 || fail "raw agent kill not recorded"

echo "== Topics, history and revive"
"$AMUX" topic new "Payments Refactor" >/dev/null
T_ID=$("$AMUX" new --topic "Payments Refactor" "topic work" -- "$FAKE_AGENT")
"$AMUX" wait "$T_ID" --state idle --timeout 20 || fail "topic session did not start"
"$AMUX" topic ls | grep -q "payments-refactor" || fail "topic missing"
[ "$("$AMUX" ls --topic payments-refactor --json | json_field 'len(d)')" = 1 ] || fail "topic filter wrong"
"$AMUX" mv "$T_ID" general
[ "$("$AMUX" ls --topic general --json | json_field "[a for a in d if a['id']=='$T_ID'][0]['topic']")" = general ] || fail "move failed"
"$AMUX" history "second turn" | grep -q "$ACP_ID" || fail "history search missed transcript text"

# Revive without session/load support: a new agent session, same amux session.
"$AMUX" resume "$ACP_ID" "after revive" >/dev/null
"$AMUX" wait "$ACP_ID" --state idle --timeout 20 || fail "revived session did not finish its prompt"
logs_have "$ACP_ID" "Working on: after revive" || fail "revived prompt missing"
logs_have "$ACP_ID" "Working on: second turn" || fail "history lost on revive"

# Revive with session/load: the agent's replay must not be duplicated.
"$AMUX" kill "$T_ID"
"$AMUX" wait "$T_ID" --state failed --timeout 20 || fail "kill not recorded"
"$AMUX" daemon restart >/dev/null
FAKE_AGENT_LOAD=1 "$AMUX" resume "$T_ID" "loaded turn" >/dev/null  # agents get the CLI's environment
"$AMUX" wait "$T_ID" --state idle --timeout 20 || fail "loaded session did not finish its prompt"
logs_have "$T_ID" "resuming agent session fake-1" || fail "session/load not used"
logs_have "$T_ID" "REPLAYED HISTORY" && fail "replayed history was shown"
"$AMUX" kill "$T_ID"

echo "== Selectors"
S_ID=$("$AMUX" new --mode plan --model large "selected" -- "$FAKE_AGENT")
"$AMUX" wait "$S_ID" --state idle --timeout 20 || fail "selector session did not start"
for _ in $(seq 50); do logs_have "$S_ID" "model: large" && break; sleep 0.1; done
logs_have "$S_ID" "permission mode: plan" || fail "launch mode not applied"
logs_have "$S_ID" "model: large" || fail "launch model not applied"
"$AMUX" set "$S_ID" mode default
for _ in $(seq 50); do logs_have "$S_ID" "permission mode: default" && break; sleep 0.1; done
logs_have "$S_ID" "permission mode: default" || fail "live mode switch not applied"
[ "$("$AMUX" ls --json | json_field "[a for a in d if a['id']=='$S_ID'][0]['acp']['mode']")" = default ] || fail "mode not reported"
"$AMUX" set "$S_ID" model huge
for _ in $(seq 30); do logs_have "$S_ID" "does not offer model 'huge'" && break; sleep 0.1; done
logs_have "$S_ID" "does not offer model 'huge'" || fail "unknown model not rejected"
"$AMUX" kill "$S_ID"

echo "PASS"
