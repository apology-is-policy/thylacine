set -u
cd "$(dirname "$0")"; h=$PWD; w=/home/runner/w; mkdir -p $w/files; cd $w
gh run download 51995920299 -R apology-is-policy/thylacine -n native-program -D prog; ls -la prog; zstd -q -d prog/*.zst -o pagepaint; chmod +x pagepaint; ldd ./pagepaint | grep -i 'not found'; ldd ./pagepaint | wc -l
(sudo apt-get update -qq; sudo apt-get install -y -qq libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core) > apt.out 2>&1 || tail -n 5 apt.out; ldd ./pagepaint | grep -i "not found"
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
sleep 1; port=$(cat port.txt)
for way in pagehide unload visible; do for t in --taken ""; do
  echo "== $way $t" >> server.log; timeout 30 ./pagepaint $t "file://$w/files/pingprobe.html?$way#from=$w/files/files-beside.js&to=$w/files/another1.html&port=$port" x.png 320 240 15 2>&1 | grep -v Fontconfig | sed "s/^/$way $t: /"
done; done
cut -d'"' -f1,2 server.log | sed -E 's/^127.0.0.1 - - //'; kill $srv
mkdir g; cp $h/taken.html $h/takentest.sh g/; bash g/takentest.sh $w/pagepaint $w/taken near goes returns pings | cut -c1-200
grep -vE 'Fontconfig' taken/goes.out taken/turns.out taken/returns.out | cut -c1-200; tail -n 12 taken/server.log | cut -c1-150
