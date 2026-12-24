// What the rest of WebKit would bring.
#include "config.h"
#include "Logging.h"
#include <WebCore/SharedMemory.h>
#include <wtf/MemoryPressureHandler.h>

// SharedMemory.cpp, whose other half needs SharedBuffer.
WebCore::SharedMemoryHandle::SharedMemoryHandle(Type&& handle, uint64_t size)
    : m_handle(WTF::move(handle))
    , m_size(size)
{
    RELEASE_ASSERT(!!m_handle);
}

#if OS(LINUX)
void WTF::MemoryPressureHandler::holdOffTimerFired() { }
#endif
