set +e
sudo apt-get install -y -q libfontconfig-dev fonts-dejavu-core gperf meson ninja-build libexpat1-dev gettext python3-setuptools python3-venv libfreetype-dev > apt.out 2>&1; echo "apt $?"
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
sed -n '84,92p' /etc/fonts/fonts.conf
gcc -O1 cage.c -lfontconfig -o cage 2>&1 | grep -E ' error: ' ; F="/etc/fonts/fonts.conf $(ls /etc/fonts/conf.d/*.conf | tr '\n' ' ')"
for m in p c cn; do env -i ./cage $m $F 2>&1 | grep -E '^(==|mono|serif|-?[0-9]+ |REFUSED|NOT)' | cut -c1-150; done
python3 -m venv v > /dev/null && v/bin/pip -q install 'meson>=1.11' 2>&1 | tail -n 1; export PATH=$PWD/v/bin:$PATH; meson --version; mkdir fcsrc && tar xf fontconfig-*.tar.* -C fcsrc --strip-components=1 && (cd fcsrc && meson setup b --default-library=static -Ddoc=disabled -Dtests=disabled -Dtools=disabled -Dcache-build=disabled -Dprefix=/usr > m.out 2>&1; ninja -C b > n.out 2>&1; tail -n 3 m.out; tail -n 2 n.out | cut -c1-160)
I=$(ls -d fcsrc/b); A=$(find fcsrc/b -name 'libfontconfig.a' | head -1); echo "lib $A"
gcc -O1 -I fcsrc -I fcsrc/b cage.c $A -lfreetype -lexpat -lm -lpthread -o cage18 2>&1 | grep -E 'error|undefined' | head -5
G="fcsrc/b/fonts.conf"; [ -f $G ] || G=$(find fcsrc/b -name fonts.conf | head -1); echo "conf $G"; sed -n '80,92p' $G
for m in p c cn; do env -i ./cage18 $m $G $(ls fcsrc/conf.d/*.conf | grep -vE '70-|10-no|10-sub' | tr '\n' ' ') 2>&1 | grep -E '^(==|mono|serif|-?[0-9]+ |REFUSED|NOT)' | cut -c1-150; done
