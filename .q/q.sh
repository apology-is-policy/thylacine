sudo apt-get update -qq && sudo apt-get install -y -qq clang-19 llvm-19 ninja-build libicu-dev libgtest-dev zstd > apt.out 2>&1 || tail -n 5 apt.out
export PATH=/usr/lib/llvm-19/bin:$PATH; mkdir w; zstd -dc stage.tar.zst | tar -xf - -C w; d=$(echo "$PWD"/w/*)
python3 "$d/webkit-ipc.py" build "$d" asan -j 4 > b.out 2>&1 || { tail -n 5 b.out; exit 1; }
cd "$d/out-asan"; export ASAN_SYMBOLIZER_PATH=/usr/lib/llvm-19/bin/llvm-symbolizer
export LSAN_OPTIONS=suppressions=$d/webkit-ipc/lsan.supp; tail -n 1 $d/webkit-ipc/lsan.supp
./ipc.t --gtest_list_tests | awk '/^[^ ]/{s=$1; next} {print s $1}' | grep -E '^(StreamFileTest|StreamConnectionTest|StreamConnectionSizedBuffer/StreamMessageTest|StreamServerConnectionTests/)' > names
wc -l < names
cat > one.sh <<'EOS'
t=$1; f=o.$(echo "$t" | tr '/ ' '__'); r=0; timeout 60 ./ipc.t --gtest_filter="$t" > "$f" 2>&1 || r=$?
echo "rc $r leaks $(grep -oE '[0-9]+ byte\(s\) leaked in [0-9]+' "$f" | head -n 1) :: $t"
EOS
xargs -P 4 -n 1 bash one.sh < names > sum.out; sort sum.out | sed -E 's/(leaks .*) :: .*/\1/' | sort | uniq -c
grep -v '^rc 0' sum.out | cut -c1-200 | sort -t: -k3 | head -n 40
for f in $(grep -l 'leak of' o.* | head -n 2); do echo "=== $f"; grep -A24 'leak of' "$f" | sed -E 's/\(\/home[^)]*\)//; s/\(BuildId[^)]*\)//; s/0x[0-9a-f]+ in //' | cut -c1-190 | head -n 90; done
