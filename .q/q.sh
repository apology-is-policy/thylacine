sudo apt-get update -qq && sudo apt-get install -y -qq clang-19 llvm-19 ninja-build libicu-dev libgtest-dev zstd > apt.out 2>&1 || tail -n 5 apt.out
export PATH=/usr/lib/llvm-19/bin:$PATH; mkdir w; zstd -dc stage.tar.zst | tar -xf - -C w; d=$(echo "$PWD"/w/*)
python3 "$d/webkit-ipc.py" build "$d" asan -j 4 > b.out 2>&1 || { tail -n 5 b.out; exit 1; }
cd "$d/out-asan"; ls *.t; export ASAN_SYMBOLIZER_PATH=/usr/lib/llvm-19/bin/llvm-symbolizer
export LSAN_OPTIONS=suppressions=$d/webkit-ipc/lsan.supp; cat $d/webkit-ipc/lsan.supp | tail -n 1
for t in 'StreamServerConnectionTests/StreamServerDidReceiveInvalidMessageTest.AsyncWithReply/ValidationError' 'StreamConnectionSizedBuffer/StreamMessageTest.SendWithAsyncReplyOnDispatcher/14'; do echo "== $t"; r=0; ./ipc.t --gtest_filter=$t > o.out 2>&1 || r=$?; echo "rc $r"; grep -c 'leak of' o.out; grep -A22 'Direct leak of' o.out | sed -E 's/\(\/home[^)]*\)//; s/\(BuildId[^)]*\)//' | cut -c1-200 | head -n 50; done
