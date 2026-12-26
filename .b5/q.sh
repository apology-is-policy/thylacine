w() { echo "#### $1 $2"; sed -n "$2p" "$1" | cut -c1-170; }
echo "## contexts of the port arms"
w Source/WebCore/rendering/RenderTheme.h 50,100
w Source/WebCore/rendering/PlatformRenderTheme.h 20,50
w Source/WebCore/page/ChromeClient.h 590,597
w Source/WebCore/loader/EmptyClients.h 174,181
w Source/WebCore/accessibility/AXCoreObject.h 66,94
w Source/WebCore/accessibility/AXCoreObject.h 1494,1516
w Source/WebCore/platform/sql/SQLiteExtras.h 28,60
w Source/WTF/wtf/PlatformEnable.h 78,125
w Source/WTF/wtf/FileSystem.h 190,204
echo "## PLATFORM(JSCONLY)"
grep -rnE 'PLATFORM\(JSCONLY\)|JSCOnly|JSCONLY' Source CMakeLists.txt --include=*.h --include=*.cpp --include=*.cmake --include=CMakeLists.txt --include=*.yaml --include=*.py --include=*.in | cut -c1-170
echo "## USE(LIBWPE) and wpe files"
grep -rnE 'USE\(LIBWPE\)|LIBWPE' Source/WebCore Source/WTF Source/cmake Source/JavaScriptCore --include=*.h --include=*.cpp --include=*.cmake --include=CMakeLists.txt | cut -c1-170
find Source/WebCore -path '*libwpe*' -type f | xargs wc -l
find Source/WebCore -path '*haiku*' -type f | xargs wc -l | tail -40
echo "## PLATFORM(HAIKU)"
grep -rnE 'PLATFORM\(HAIKU\)' Source/WebCore Source/WTF --include=*.h --include=*.cpp | cut -c1-150
echo "## ALL_PORTS"
grep -rnE 'ALL_PORTS|PlayStation|Haiku' Source/cmake CMakeLists.txt Source/CMakeLists.txt Source/WebCore/CMakeLists.txt Source/WTF/wtf/CMakeLists.txt Source/WebCore/PAL/pal/CMakeLists.txt | grep -v 'OptionsPlayStation\|OptionsHaiku' | cut -c1-170 | head -40
echo "## platform arms with an error or without a default"
grep -rnE '^#(elif|if) PLATFORM\((WPE|GTK|WIN)\)' Source/WebCore/platform --include=*.h | cut -c1-150 | head -120
