cd "$(dirname "$0")" || exit 1; mkdir -p www; (cd www; exec python3 -u ../windowserve.py . > ../srv.out 2>../srv.err) & 
for i in $(seq 40); do grep -q ^port srv.out 2>/dev/null && break; sleep .25; done; p=$(sed -nE 's/^known ([0-9]+) .*/\1/p' srv.out)
curl -skS -o /dev/null -w '%{size_download} bytes, exit %{exitcode}\n' "https://127.0.0.1:$p/open?whole.txt"
cc -o pause pause.c $(ls /usr/lib/*/libcurl.so.4 | head -1) && for how in 0 1; do for f in 'whole.txt' 'part.txt,reset' 'harm.txt,harm'; do ./pause "https://127.0.0.1:$p/open?$f" $how; done; done; for f in more.txt more.txt,cut; do ./pause "https://127.0.0.1:$p/chunked?$f" 0; done
pkill -f "$PWD/www/../windowserve.py" ; kill %1 2>/dev/null; pkill -P $$ python3; true
