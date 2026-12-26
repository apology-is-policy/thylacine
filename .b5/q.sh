show() { echo "#### $1 ($(wc -l < "$1"))"; awk 'BEGIN{h=0} /^\/\*/&&!h{c=1} {if(!c)print} /\*\//{if(c){c=0;h=1}}' "$1" | cat -s; }
for f in $(cd Source/WebCore && find . -ipath '*playstation*' -type f | sort); do show "Source/WebCore/$f"; done
echo "#### WebCore CMake platform includes"; cat Source/WebCore/platform/Skia.cmake Source/WebCore/platform/TextureMapper.cmake Source/WebCore/platform/Curl.cmake Source/WebCore/platform/OpenSSL.cmake Source/WebCore/platform/FreeType.cmake 2>/dev/null
for f in Source/WebCore/platform/Skia.cmake Source/WebCore/platform/FreeType.cmake; do ls -la $f; done
echo "#### haiku files"; find Source/WebCore Source/WebKit -ipath '*haiku*' -type f | sort | head -80
