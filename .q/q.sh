sudo apt-get update -qq && sudo apt-get install -y -qq clang-19 llvm-19 ninja-build libicu-dev libgtest-dev zstd > apt.out 2>&1 || tail -n 5 apt.out
export PATH=/usr/lib/llvm-19/bin:$PATH; mkdir w; zstd -dc stage.tar.zst | tar -xf - -C w; d=$(echo "$PWD"/w/*)
python3 "$d/webkit-ipc.py" build "$d" asan -j 4 > b.out 2>&1 || { tail -n 5 b.out; exit 1; }
cd "$d/out-asan"; ls *.t; export ASAN_SYMBOLIZER_PATH=/usr/lib/llvm-19/bin/llvm-symbolizer
for t in StreamConnectionWorkQueueTest.IsCurrentAtStopNoCrash StreamConnectionTest.InvalidateUnopened; do echo "== $t"; r=0; ./ipc.t --gtest_filter=$t > o.out 2>&1 || r=$?; echo "rc $r"; grep -A24 'leak of' o.out | cut -c1-190 | head -n 60; done
