# every egl* and gl* function the engine's own sources and its Skia call by name (not through a table)
cd Source
echo "== egl calls"; grep -rhoE '\begl[A-Z][A-Za-z0-9]+\(' WebCore WebKit ThirdParty/skia/src/gpu/ganesh/gl ThirdParty/skia/modules 2>/dev/null | sort | uniq -c | sort -rn | head -60
echo "== gl calls in WebCore's platform/graphics and WebKit"; grep -rhoE '\bgl[A-Z][A-Za-z0-9]+\(' WebCore/platform/graphics/{texmap,egl,skia,gbm,coordinated,opengl} WebKit/{WebProcess,Shared,UIProcess} 2>/dev/null | sort | uniq -c | sort -rn | awk '{printf "%s ",$2}'; echo
echo "== Skia's GL files in its cmake"; grep -nE 'gl/|egl' ThirdParty/skia/CMakeLists.txt | head -80
