#!/bin/bash
# Full FreeSWITCH/mod_sofia + SIPp TCP/TLS call benchmark.
#
# Usage:
#   FS_PREFIX=/path/to/freeswitch SIPP_BIN=/path/to/sipp \
#     ./run_sofia_sipp_bench.sh <uring|suonly|epoll> <tcp|tls> <round> [rate] [calls] [conn] [clients]
#
# rate/calls are totals across clients.  conn=1 uses one TCP/TLS connection
# per SIPp process (t1/l1); conn=n uses one connection per call (tn/ln).
# The FreeSWITCH instance is generated in CONF_DIR and stopped on exit.
# Environment overrides: FS_PREFIX, SIPP_BIN, CONF_DIR, CERT_DIR, OUT_ROOT,
# WORK_ROOT, EVENT_PORT.  Run under systemd-run/taskset externally
# when a constrained CPU/memory scope is required.
set -u
mode=$1
proto=$2
round=$3
rate=${4:-1000}
calls=${5:-10000}
conn=${6:-1}
clients=${7:-1}
prepare_config() {
  mkdir -p "$conf/autoload_configs" "$conf/sip_profiles" "$conf/dialplan" "$certdir"
  cat > "$conf/freeswitch.xml" <<'XML'
<?xml version="1.0"?>
<document type="freeswitch/xml">
  <X-PRE-PROCESS cmd="include" data="vars.xml"/>
  <section name="configuration" description="Various Configuration">
    <X-PRE-PROCESS cmd="include" data="autoload_configs/*.xml"/>
  </section>
  <section name="dialplan" description="Regex/XML Dialplan">
    <X-PRE-PROCESS cmd="include" data="dialplan/*.xml"/>
  </section>
</document>
XML
  cat > "$conf/vars.xml" <<'XML'
<include><X-PRE-PROCESS cmd="set" data="global_codec_prefs=PCMU"/></include>
XML
  cat > "$conf/autoload_configs/modules.conf.xml" <<'XML'
<configuration name="modules.conf" description="Modules">
  <modules>
    <load module="mod_console"/>
    <load module="mod_event_socket"/>
    <load module="mod_sofia"/>
    <load module="mod_commands"/>
    <load module="mod_dptools"/>
    <load module="mod_dialplan_xml"/>
  </modules>
</configuration>
XML
  cat > "$conf/autoload_configs/switch.conf.xml" <<'XML'
<configuration name="switch.conf" description="Core Configuration">
  <settings>
    <param name="max-sessions" value="20000"/>
    <param name="sessions-per-second" value="10000"/>
    <param name="loglevel" value="warning"/>
    <param name="rtp-start-port" value="16384"/>
    <param name="rtp-end-port" value="32768"/>
  </settings>
</configuration>
XML
  cat > "$conf/autoload_configs/sofia.conf.xml" <<'XML'
<configuration name="sofia.conf" description="sofia Endpoint">
  <global_settings>
    <param name="log-level" value="0"/>
    <param name="tracelevel" value="0"/>
  </global_settings>
  <profiles>
    <X-PRE-PROCESS cmd="include" data="../sip_profiles/*.xml"/>
  </profiles>
</configuration>
XML
  cat > "$conf/sip_profiles/internal.xml" <<XML
<profile name="internal">
  <settings>
    <param name="auth-calls" value="false"/>
    <param name="dialplan" value="XML"/>
    <param name="context" value="default"/>
    <param name="codec-prefs" value="PCMU"/>
    <param name="rtp-ip" value="127.0.0.1"/>
    <param name="sip-ip" value="127.0.0.1"/>
    <param name="sip-port" value="5060"/>
    <param name="sip-trace" value="no"/>
    <param name="debug" value="0"/>
    <param name="max-recv-requests-per-second" value="0"/>
    <param name="max-proceeding" value="10000"/>
    <param name="tls" value="true"/>
    <param name="tls-only" value="false"/>
    <param name="tls-sip-port" value="5061"/>
    <param name="tls-cert-dir" value="$certdir"/>
    <param name="tls-verify-policy" value="none"/>
    <param name="tls-version" value="tlsv1.2"/>
  </settings>
</profile>
XML
  cat > "$conf/dialplan/default.xml" <<'XML'
<include>
  <context name="default">
    <extension name="bench">
      <condition field="destination_number" expression="^1000$">
        <action application="answer"/>
        <action application="park"/>
      </condition>
    </extension>
  </context>
</include>
XML
  cat > "$conf/autoload_configs/event_socket.conf.xml" <<XML
<configuration name="event_socket.conf" description="Socket Client">
  <settings>
    <param name="nat-map" value="false"/>
    <param name="listen-ip" value="127.0.0.1"/>
    <param name="listen-port" value="$event_port"/>
    <param name="password" value="ClueCon"/>
  </settings>
</configuration>
XML
  if [ ! -s "$certdir/agent.pem" ]; then
    openssl req -x509 -newkey rsa:2048 -nodes \
      -keyout "$certdir/agent-key.pem" -out "$certdir/agent-cert.pem" \
      -days 3650 -subj /CN=127.0.0.1 >/dev/null 2>&1 || return 1
    cat "$certdir/agent-cert.pem" "$certdir/agent-key.pem" > "$certdir/agent.pem"
    cp "$certdir/agent-cert.pem" "$certdir/cafile.pem"
  fi
}

ulimit -n 65535 || true
fs_prefix=${FS_PREFIX:-/usr/local/freeswitch}
mod_dir=${MOD_DIR:-$fs_prefix/lib/freeswitch/mod}
sipp=${SIPP_BIN:-sipp}
conf=${CONF_DIR:-/tmp/sofia-sipp-conf}
certdir=${CERT_DIR:-/tmp/sofia-sipp-cert}
outroot=${OUT_ROOT:-$PWD/sofia-sipp-results}
workroot=${WORK_ROOT:-/tmp/sofia-sipp-work}
event_port=${EVENT_PORT:-18021}
tag="${proto}_${conn}_${mode}_${round}_c${clients}"
out="$outroot/$tag"
runtime="$workroot/runtime-$tag"
prepare_config
rm -rf "$out" "$runtime"
mkdir -p "$out" "$runtime/log" "$runtime/db" "$runtime/run"
cli="$fs_prefix/bin/fs_cli -P $event_port -p ClueCon"
if [ "$mode" = uring ]; then
  export FS_SIP_IO_URING=on FS_SIP_IO_URING_PACKET=on
  unset SU_PORT
elif [ "$mode" = suonly ]; then
  # Diagnostic mode: io_uring su_port with legacy packet tport.
  export FS_SIP_IO_URING=on FS_SIP_IO_URING_PACKET=off
  unset SU_PORT
else
  export FS_SIP_IO_URING=off FS_SIP_IO_URING_PACKET=off SU_PORT=epoll
fi
"$fs_prefix/bin/freeswitch" -ncwait -nonat -conf "$conf" -mod "$mod_dir" \
  -log "$runtime/log" -db "$runtime/db" -run "$runtime/run" >"$out/fs_start.log" 2>&1
pid=$(cat "$runtime/run/freeswitch.pid")
echo "$pid" > "$out/fs.pid"
cleanup() {
  kill -TERM "$pid" 2>/dev/null || true
  for _ in $(seq 1 50); do
    kill -0 "$pid" 2>/dev/null || return 0
    sleep 0.1
  done
  kill -KILL "$pid" 2>/dev/null || true
}
trap cleanup EXIT
$cli -x "sofia status" >"$out/sofia_status.txt" 2>&1
$cli -x "sofia io_uring_stats" >"$out/stats_before.txt" 2>&1
if ! grep -q 'sip:mod_sofia@127.0.0.1:5060' "$out/sofia_status.txt"; then
  echo "FAIL internal profile not running" >&2
  exit 1
fi
if [ "$mode" = uring ]; then
  grep -q 'packet_io: enabled=1 installed=1' "$out/stats_before.txt" || { echo "FAIL uring not installed" >&2; exit 1; }
else
  grep -q 'packet_io: enabled=0 installed=0' "$out/stats_before.txt" || { echo "FAIL epoll mode packet shim enabled" >&2; exit 1; }
fi
# Allow profile worker threads and media initialization to settle after
# -ncwait before applying the first request burst.
sleep 2
# Wait for all server-side calls to finish before sampling CPU.  SIPp
# completion alone does not mean FreeSWITCH has finished teardown.
wait_quiescent() {
  local label=$1 timeout_ms=$2 start now count
  start=$(date +%s%3N)
  while :; do
    count=$($cli -x "show calls count" 2>/dev/null | awk '/^[0-9]+ total\./ {print $1; exit}')
    if [ "$count" = "0" ]; then
      now=$(date +%s%3N)
      echo $((now - start))
      return 0
    fi
    now=$(date +%s%3N)
    if [ $((now - start)) -ge "$timeout_ms" ]; then
      echo "FAIL $label server calls not quiescent (count=$count)" >&2
      return 1
    fi
    sleep 0.1
  done
}

run_sipp() {
  local label=$1 n=$2 localport=$3
  local rundir="$out/$label"
  mkdir -p "$rundir"
  local rport transport extra
  if [ "$proto" = tls ]; then
    rport=5061
    transport="l$conn"
    extra="-tls_version 1.2 -tls_cert $certdir/agent-cert.pem -tls_key $certdir/agent-key.pem"
  else
    rport=5060
    transport="t$conn"
    extra=""
  fi
  (cd "$rundir" && /usr/bin/time -f 'user_s=%U\nsys_s=%S\nwall_s=%e\nmaxrss_kb=%M' -o "$out/${label}_time.txt" \
    "$sipp" "127.0.0.1:$rport" -s 1000 -sn uac -t "$transport" -m "$n" -r "$rate" -l 2000 -d 50 \
    -i 127.0.0.1 -p "$localport" -timeout 120s -timeout_error \
    -trace_err -error_file "$out/${label}_errors.log" \
    -trace_screen -screen_file "$out/${label}_screen.log" \
    -trace_stat -stf "$out/${label}_stats.csv" \
    -trace_rtt -rtt_freq 1 $extra >"$out/${label}_stdout.log" 2>&1)
}
orig_rate=$rate
warm_rate=$rate
if [ "$warm_rate" -gt 100 ]; then warm_rate=100; fi
rate=$warm_rate
run_sipp warmup 1000 5070 || { echo "FAIL warmup sipp rc=$?" >&2; exit 1; }
rate=$orig_rate
warmup_quiesce_ms=$(wait_quiescent warmup 30000) || exit 1
# Measurement starts only after warmup and server-side teardown are complete.
t0=$(awk '{print $14+$15}' "/proc/$pid/stat")
w0=$(date +%s%N)
set +e
sipp_rc=0
if [ "$clients" -le 1 ]; then
  run_sipp "measured/c1" "$calls" 5080 || sipp_rc=$?
else
  client_pids=""
  for c in $(seq 1 "$clients"); do
    per_calls=$((calls / clients + (c <= calls % clients ? 1 : 0)))
    per_rate=$((rate / clients + (c <= rate % clients ? 1 : 0)))
    if [ "$per_calls" -lt 1 ] || [ "$per_rate" -lt 1 ]; then
      echo "FAIL calls/rate must be >= clients" >&2
      exit 1
    fi
    ( rate=$per_rate run_sipp "measured/c$c" "$per_calls" "$((5080 + c))" ) &
    client_pids="$client_pids $!"
  done
  for cpid in $client_pids; do
    wait "$cpid" || sipp_rc=1
  done
fi
set -e
measured_quiesce_ms=$(wait_quiescent measured 30000) || exit 1
w1=$(date +%s%N)
t1=$(awk '{print $14+$15}' "/proc/$pid/stat")
$cli -x "sofia io_uring_stats" >"$out/stats_after.txt" 2>&1
$cli -x "show calls count" >"$out/calls_after.txt" 2>&1
kill -TERM "$pid" 2>/dev/null || true
for i in $(seq 1 100); do
  kill -0 "$pid" 2>/dev/null || break
  sleep 0.1
done
python3 -I - "$out" "$mode" "$proto" "$conn" "$round" "$rate" "$calls" "$sipp_rc" "$t0" "$t1" "$w0" "$w1" "$clients" "$warmup_quiesce_ms" "$measured_quiesce_ms" <<'PY'
import json, os, re, statistics, sys
out,mode,proto,conn,round_,rate,calls,sipp_rc,t0,t1,w0,w1,clients,warmup_quiesce_ms,measured_quiesce_ms=sys.argv[1:]
def text(name):
    p=os.path.join(out,name)
    return open(p,errors='replace').read() if os.path.exists(p) else ''
def counter(screen,name):
    m=re.search(r'^\s*'+re.escape(name)+r'\s*\|\s*([0-9,]+)\s*\|\s*([0-9,]+)',screen,re.M)
    return int(m.group(2).replace(',','')) if m else None
screens=[]
timevals={'user_s':0.0,'sys_s':0.0,'wall_s':0.0,'maxrss_kb':0.0}
rtts=[]
measured_dir=os.path.join(out,'measured')
for root,dirs,files in os.walk(measured_dir) if os.path.isdir(measured_dir) else []:
    for fn in files:
        path=os.path.join(root,fn)
        if fn.endswith('_screen.log'):
            screens.append(open(path,errors='replace').read())
        elif fn.endswith('_time.txt'):
            vals={}
            for k,v in re.findall(r'^(user_s|sys_s|wall_s|maxrss_kb)=(.*)$',open(path,errors='replace').read(),re.M): vals[k]=float(v)
            for k in ('user_s','sys_s','maxrss_kb'): timevals[k]+=vals.get(k,0.0)
            timevals['wall_s']=max(timevals['wall_s'],vals.get('wall_s',0.0))
        elif fn.endswith('_rtt.csv'):
            for line in open(path,errors='replace'):
                if line.startswith('Date_ms'): continue
                parts=line.strip().split(';')
                if len(parts)>=2:
                    try: rtts.append(float(parts[1]))
                    except ValueError: pass
rtts.sort()
success=failed=0
for screen in screens:
    success+=counter(screen,'Successful call') or 0
    failed+=counter(screen,'Failed call') or 0
if not screens:
    success=failed=None
hz=os.sysconf('SC_CLK_TCK')
wall=(int(w1)-int(w0))/1e9
fs_cpu=(int(t1)-int(t0))/hz
def pct(p): return rtts[min(len(rtts)-1,int(len(rtts)*p))] if rtts else None
result={
 'mode':mode,'proto':proto,'connection_mode':conn,'clients':int(clients),'round':int(round_),'rate_target':int(rate),
 'warmup_quiesce_ms':int(warmup_quiesce_ms),'measured_quiesce_ms':int(measured_quiesce_ms),
 'calls_target':int(calls),'sipp_rc':int(sipp_rc),'successful_calls':success,'failed_calls':failed,
 'wall_s':wall,'client_wall_s':timevals.get('wall_s'),'fs_cpu_s':fs_cpu,'fs_cpu_us_per_success':fs_cpu*1e6/success if success else None,
 'fs_cores':fs_cpu/wall if wall>0 else None,'sipp_time':timevals,
 'rtt_samples':len(rtts),'rtt_mean_ms':statistics.mean(rtts) if rtts else None,
 'rtt_p50_ms':pct(.50),'rtt_p99_ms':pct(.99),'rtt_p999_ms':pct(.999),
 'stats_before':text('stats_before.txt'),'stats_after':text('stats_after.txt')}
json.dump(result,open(os.path.join(out,'result.json'),'w'),indent=2)
print(json.dumps({k:v for k,v in result.items() if not k.startswith('stats_')},sort_keys=True))
if int(sipp_rc) != 0 or success != int(calls) or failed not in (0,None): sys.exit(1)
PY

pyrc=$?
echo "python_rc=$pyrc" >&2
exit "$pyrc"
