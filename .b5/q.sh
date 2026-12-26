echo "## PLATFORM(PLAYSTATION) outside its own files"
grep -rnE 'PLATFORM\(PLAYSTATION\)|OS\(PLAYSTATION\)|PORT.*PlayStation|PLAYSTATION' Source --include=*.h --include=*.cpp --include=*.cmake --include=CMakeLists.txt --include=*.in --include=*.yaml --include=*.py --include=*.idl --include=*.messages.in | grep -viE '^[^:]*playstation' | cut -c1-190
echo "## sharedDisplay() callers"
grep -rnE 'sharedDisplay\(\)|sharedDisplayIfExists' Source/WebCore Source/WebKit --include=*.cpp --include=*.h | cut -c1-170
echo "## wpe/ includes"
grep -rlE '#include <wpe/' Source | sort
echo "## who includes EGL or GLES"
grep -rlE '#include <(EGL|GLES|GLES2|GLES3|KHR)/' Source/WebCore Source/WebKit | sort | head -60
echo "## OS(THYLACINE)"
grep -rlE 'THYLACINE|__thylacine__' Source | sort
echo "## sizes"
du -sm Source/ThirdParty/* Source/WebCore Source/WebKit Source/JavaScriptCore | sort -rn | head -20
