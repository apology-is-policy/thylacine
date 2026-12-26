uname -m; sudo apt-get install -y -qq strace autoconf > /dev/null 2>&1
echo "-- the program itself"; r=0; timeout 5 ./c || r=$?; echo "rc $r (124 = still running after 5 s)"
r=0; timeout 3 strace -o t ./c || r=$?; echo "traced rc $r, $(wc -l < t) calls"; head -n 14 t; echo ...; tail -n 2 t
mkdir w; cd w; printf 'AC_INIT([x],[1])\nAC_CANONICAL_HOST\nAC_PROG_CC\nAC_OUTPUT\n' > configure.ac; cp /usr/share/misc/config.guess /usr/share/misc/config.sub /usr/share/autoconf/build-aux/install-sh . 2>/dev/null; autoconf || exit 1
cat > cc <<'C'
#!/bin/bash
# plays a cross compiler: what it "links" is the program above
o=a.out; prev=; for a in "$@"; do [ "$prev" = -o ] && o=$a; prev=$a; done
case " $* " in *" -c "*|*" --version "*|*" -v "*|*" -V "*|*" -E "*) exec gcc "$@";; esac
cp ../c "$o"
C
chmod +x cc
for b in '' "--build=$(./config.guess)"; do echo "-- configure --host=aarch64-unknown-linux-musl $b"; r=0; timeout 20 ./configure --host=aarch64-unknown-linux-musl $b CC="$PWD/cc" > o 2>&1 || r=$?; echo "rc $r"; grep -E 'cross compiling|build system|host system' o; done
