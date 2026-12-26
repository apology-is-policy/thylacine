set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w/files; cd $w
gh run download 51995920299 -R apology-is-policy/thylacine -n native-program -D prog; zstd -q -d prog/*.zst -o pagepaint; chmod +x pagepaint
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core bpftrace binutils) > apt.out 2>&1 || tail -n 5 apt.out
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
cp $h/pingprobe.html files/; echo x > files/files-beside.js; echo '<!DOCTYPE html><title>...</title><script>setTimeout(() => { document.title = "another page"; }, 500)</script>' > files/another1.html
cat > server.py <<'P'
import http.server, socketserver
class A(http.server.BaseHTTPRequestHandler):
    def do_POST(self): self.send_response(200); self.send_header('Access-Control-Allow-Origin','*'); self.end_headers()
    def do_GET(self): self.do_POST()
class S(socketserver.ThreadingTCPServer): allow_reuse_address = daemon_threads = True
with S(('127.0.0.1', 0), A) as s: print(s.server_address[1], flush=True); s.serve_forever()
P
python3 server.py > port.txt 2> server.log & srv=$!
nm pagepaint | grep -E ' [Tt] ' > nm.txt; wc -l nm.txt
: > bt.bt
for pat in 'PingLoader9loadImage' 'PingLoader13startPingLoad' 'WebLoaderStrategy13startPingLoad' 'NetworkConnectionToWebProcess8loadPing' 'FrameLoader21reportLocalLoadFailed' 'NetworkConnectionToWebProcess24didReceiveInvalidMessage' 'NetworkProcessProxy19terminateWebProcess' 'WebProcessProxy18requestTermination' 'PingLoadC2' 'CachedResourceLoader12requestImage' 'WebPageProxy29continueNavigationInNewProcess'; do
  grep -E "$pat" nm.txt | awk '{print $3}' | grep -v '[$]' | grep -v CallableWrapper | grep -v ZThn | head -n 2 | while read -r s; do echo "sym $s" | cut -c1-120; echo "uprobe:$w/pagepaint:$s { printf(\"%d %s %d $pat\\n\", elapsed / 1000000, comm, pid); }" >> bt.bt; done
done
sudo bpftrace bt.bt > bt.out 2> bt.err & for i in $(seq 40); do grep -q Attaching bt.out && break; sleep 1; done; sleep 3; port=$(cat port.txt); head -n 5 bt.err | cut -c1-200
for t in --taken ""; do
  echo "== run $t" >> server.log; echo "== run $t"; before=$(wc -l < bt.out)
  timeout 30 ./pagepaint $t "file://$w/files/pingprobe.html?pagehide#from=$w/files/files-beside.js&to=$w/files/another1.html&port=$port" x.png 320 240 15 2>&1 | grep -v Fontconfig
  sleep 2; tail -n +$((before+1)) bt.out | head -n 40
done
kill $srv; sudo pkill bpftrace
