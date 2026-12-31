#!/usr/bin/env bash
# Off-screen Hyprland virtual monitor for bloodplayer tests and benchmarks.
#
#   scripts/vdisplay.sh start            create BP-VIRTUAL + rules for bloodplayer windows
#   scripts/vdisplay.sh stop             remove the rules and virtual output
#   scripts/vdisplay.sh status           show whether the virtual monitor is ready
#   scripts/vdisplay.sh run -- CMD...    run CMD with bloodplayer windows routed off-screen
#
# Windows with app_id/class `bloodplayer` are sent silently to workspace `bp-agent` on the
# headless output `BP-VIRTUAL`; they never map on a physical monitor and do not take focus.
# Override names with BLOODPLAYER_VMONITOR / BLOODPLAYER_VWORKSPACE / BLOODPLAYER_VRULE.
set -euo pipefail

NAME="${BLOODPLAYER_VMONITOR:-BP-VIRTUAL}"
WORKSPACE="${BLOODPLAYER_VWORKSPACE:-bp-agent}"
RULE="${BLOODPLAYER_VRULE:-bloodplayer-vdisplay}"
VMODE="${BLOODPLAYER_VMODE:-2560x1600@60}"

have_hypr() {
  command -v hyprctl >/dev/null 2>&1 && hyprctl version >/dev/null 2>&1
}

monitor_exists() {
  hyprctl monitors -j 2>/dev/null | grep -q "\"name\": \"$NAME\""
}

rules_active() {
  if command -v jq >/dev/null 2>&1; then
    hyprctl workspaces -j 2>/dev/null | jq -e --arg w "$WORKSPACE" --arg m "$NAME" 'any(.[]; .name == $w and .monitor == $m)' >/dev/null 2>&1
  else
    hyprctl workspaces -j 2>/dev/null | grep -A6 "\"name\": \"$WORKSPACE\"" | grep -q "\"monitor\": \"$NAME\""
  fi
}

start() {
  if ! have_hypr; then
    echo "vdisplay: no Hyprland session (hyprctl unavailable)" >&2
    return 1
  fi
  if ! monitor_exists; then
    hyprctl output create headless "$NAME" >/dev/null
    sleep 0.2
  fi
  hyprctl eval "hl.monitor({ output = \"$NAME\", mode = \"$VMODE\", position = \"auto\", scale = 1 })" >/dev/null 2>&1 || true
  hyprctl eval "_G.__bp_rule = hl.window_rule({ name = \"$RULE\", enabled = true, match = { class = \"^bloodplayer$\" }, workspace = \"$WORKSPACE silent\", no_focus = true, no_anim = true, float = true, border_size = 0, rounding = 0, no_shadow = true }); _G.__bp_ws = hl.workspace_rule({ workspace = \"$WORKSPACE\", monitor = \"$NAME\", persistent = true, gaps_in = 0, gaps_out = 0, no_border = true, no_rounding = true, no_shadow = true }); _G.__bp_mon = \"$NAME\"" >/dev/null
  sleep 0.2
  # Make the routed workspace the active one on the virtual monitor (never on a physical one).
  hyprctl eval "local m = hl.get_monitor(\"$NAME\"); if m then m:set_workspace(\"$WORKSPACE\") end" >/dev/null 2>&1 || true
  sleep 0.1
  if ! rules_active; then
    echo "vdisplay: failed to bind workspace $WORKSPACE to $NAME" >&2
    return 1
  fi
}

stop() {
  if have_hypr; then
    hyprctl eval "if _G.__bp_rule then _G.__bp_rule:set_enabled(false); _G.__bp_rule = nil end; if _G.__bp_ws then _G.__bp_ws:set_enabled(false); _G.__bp_ws = nil end; _G.__bp_mon = nil" >/dev/null 2>&1 || true
    if monitor_exists; then
      # Only remove the output once no bloodplayer window remains on its workspace.
      if ! hyprctl clients -j 2>/dev/null | grep -q '"class": "bloodplayer"'; then
        hyprctl output remove "$NAME" >/dev/null 2>&1 || true
      fi
    fi
  fi
}

status() {
  if ! have_hypr; then
    echo '{"ok":false,"reason":"no Hyprland session"}'
    return 1
  fi
  local mon=false rules=false active=false
  monitor_exists && mon=true
  rules_active && rules=true
  if $mon && command -v jq >/dev/null 2>&1; then
    active="$(hyprctl monitors -j 2>/dev/null | jq -r --arg m "$NAME" --arg w "$WORKSPACE" 'any(.[]; .name == $m and .activeWorkspace.name == $w)' 2>/dev/null || echo false)"
  fi
  printf '{"ok":true,"monitor":"%s","workspace":"%s","monitor_exists":%s,"rules_active":%s,"workspace_active":%s}\n' "$NAME" "$WORKSPACE" "$mon" "$rules" "$active"
}

case "${1:-status}" in
  start)
    start
    ;;
  stop)
    stop
    ;;
  status)
    status
    ;;
  run)
    shift
    [[ "${1:-}" == "--" ]] && shift
    if [[ $# -eq 0 ]]; then
      echo "usage: $0 run -- CMD..." >&2
      exit 2
    fi
    created=0
    if ! monitor_exists || ! rules_active; then
      start
      created=1
    fi
    rc=0
    "$@" || rc=$?
    # Give the client a moment to release its buffers before removing the output.
    if [[ $created == 1 ]]; then
      sleep 0.1
      stop
    fi
    exit "$rc"
    ;;
  *)
    echo "usage: $0 start|stop|status|run -- CMD..." >&2
    exit 2
    ;;
esac
