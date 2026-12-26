sudo apt-get update -qq && sudo apt-get install -y -qq clang-19 llvm-19 ninja-build libicu-dev libgtest-dev zstd > apt.out 2>&1 || tail -n 5 apt.out
export PATH=/usr/lib/llvm-19/bin:$PATH; mkdir w; zstd -dc stage.tar.zst | tar -xf - -C w; d=$(echo "$PWD"/w/*)
python3 "$d/webkit-ipc.py" build "$d" asan -j 4 > b.out 2>&1 || { tail -n 5 b.out; exit 1; }
cd "$d/out-asan"; export ASAN_SYMBOLIZER_PATH=/usr/lib/llvm-19/bin/llvm-symbolizer
export LSAN_OPTIONS=suppressions=$d/webkit-ipc/lsan.supp
cut_() { sed -E 's/\(\/home[^)]*\)//; s/\(BuildId[^)]*\)//; s/0x[0-9a-f]+ in //; s#/home/runner/[^ ]*/##' | cut -c1-210; }
for t in 'StreamConnectionTest.*' 'StreamFileTest.*'; do n=$(echo "$t" | cut -d. -f1); r=0; ./ipc.t --gtest_filter="$t" > "$n.out" 2>&1 || r=$?
echo "=== $t rc $r: $(grep -c '^\[       OK' "$n.out") tests, $(grep -c 'leak of' "$n.out") kinds"; ./ipc.t --gtest_filter="$t" --gtest_list_tests | cut -c1-80; grep -A28 'leak of' "$n.out" | cut_ | head -n 100; done
# how many tests together does it take: pairs of one test with itself
for k in 1 2 3; do r=0; ./ipc.t --gtest_filter='StreamConnectionTest.*' --gtest_repeat=$k > rep.out 2>&1 || r=$?; echo "repeat $k rc $r $(grep -oE '[0-9]+ byte\(s\) leaked in [0-9]+' rep.out | tail -n 1)"; done
