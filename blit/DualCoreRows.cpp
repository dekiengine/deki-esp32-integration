// Large blits on both cores of the ESP32-P4. See DualCoreRows.h.

#include "DualCoreRows.h"

#if defined(ESP32)
#include <sdkconfig.h>  // CONFIG_IDF_TARGET_*, CONFIG_FREERTOS_UNICORE
#endif

#if defined(ESP32) && defined(CONFIG_IDF_TARGET_ESP32P4) && !defined(CONFIG_FREERTOS_UNICORE)

#include <deki/LogSystem.h>

#include <esp_cpu.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace DekiEsp32::Blit
{

namespace
{

// One task says something is ready, the other waits for it: in place for a
// while, since the strips of a frame follow each other within microseconds and
// going to sleep and waking costs more than most of those waits, then asleep.
class Signal
{
public:
    // Orders the two cores' memory: what was written before it is there for
    // whoever Wait let go on.
    void Give()
    {
        m_Given.fetch_add(1);
        if (m_Asleep.exchange(false))
        {
            xTaskNotifyGive(m_Waiter);
        }
    }

    void Wait(uint32_t cyclesInPlace)
    {
        const uint32_t from = esp_cpu_get_cycle_count();
        while (m_Given.load() == m_Taken && esp_cpu_get_cycle_count() - from < cyclesInPlace)
        {
        }
        while (m_Given.load() == m_Taken)
        {
            m_Waiter = xTaskGetCurrentTaskHandle();
            m_Asleep.store(true);
            // Given just before that: then nobody wakes this task, or it has
            // been already.
            if (m_Given.load() == m_Taken || !m_Asleep.exchange(false))
            {
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            }
        }
        ++m_Taken;
    }

private:
    std::atomic<uint32_t> m_Given{ 0 };
    uint32_t m_Taken = 0;
    std::atomic<bool> m_Asleep{ false };
    TaskHandle_t m_Waiter = nullptr;
};

// 100 us at 360 MHz: longer than what lies between two strips.
constexpr uint32_t kInPlaceCycles = 36000;
Signal s_Ready;
Signal s_Done;

// The lower half of the blit being drawn: the worker's between the two
// signals, the caller's otherwise.
struct Half
{
    // Set instead of `job` for rows shared out as they are drawn.
    QuadBlit::SharedRowsJob shared = nullptr;
    QuadBlit::RowsJob job = nullptr;
    void* context = nullptr;
    int32_t startY = 0;
    int32_t endY = 0;
};
Half s_Half;
TaskHandle_t s_Worker = nullptr;
BaseType_t s_WorkerCore = -1;
bool s_Failed = false;
// How much of the rows the worker is given, and when it was done with its
// last ones: moved a little each time, towards both cores being done at once.
// Handing the rows out one by one evens it out too, and costs more than it
// saves: every turn sets up each picture again.
float s_WorkerShare = 0.5f;
uint32_t s_WorkerTook = 0;

void Worker(void*)
{
    for (;;)
    {
        s_Ready.Wait(kInPlaceCycles);
        if (s_Half.shared)
        {
            const uint32_t from = esp_cpu_get_cycle_count();
            s_Half.shared(s_Half.context, 1, s_Half.startY, s_Half.endY);
            s_WorkerTook = esp_cpu_get_cycle_count() - from;
        }
        else
        {
            s_Half.job(s_Half.context, s_Half.startY, s_Half.endY);
        }
        s_Done.Give();
    }
}

bool EnsureWorker()
{
    if (s_Worker)
    {
        return true;
    }
    if (s_Failed)
    {
        return false;
    }
    // The core the game is not drawing on, above everything but the
    // system's own tasks there, so the half starts at once.
    s_WorkerCore = xPortGetCoreID() == 0 ? 1 : 0;
    if (xTaskCreatePinnedToCore(&Worker, "deki_rows", 8192, nullptr, configMAX_PRIORITIES - 3, &s_Worker,
                                s_WorkerCore) != pdPASS)
    {
        s_Failed = true;
        s_Worker = nullptr;
        DEKI_LOG_WARNING("DualCoreRows: no worker on core %d; blits stay on one core", static_cast<int>(s_WorkerCore));
        return false;
    }
    DEKI_LOG_INFO("DualCoreRows: large blits draw their lower rows on core %d", static_cast<int>(s_WorkerCore));
    return true;
}

}  // namespace

bool HasDualCoreRows()
{
    return true;
}

bool DualCoreRows(QuadBlit::RowsJob job, void* context, int32_t startY, int32_t splitY, int32_t endY)
{
    if (!EnsureWorker() || xPortGetCoreID() == s_WorkerCore)
    {
        return false;
    }
    s_Half.shared = nullptr;
    s_Half.job = job;
    s_Half.context = context;
    s_Half.startY = splitY;
    s_Half.endY = endY;
    s_Ready.Give();
    job(context, startY, splitY);
    s_Done.Wait(kInPlaceCycles);
    return true;
}

bool SharedCoreRows(QuadBlit::SharedRowsJob job, void (*first)(void*), void* context, int32_t startY, int32_t endY)
{
    if (!EnsureWorker() || xPortGetCoreID() == s_WorkerCore)
    {
        return false;
    }
    const int32_t rows = endY - startY;
    const int32_t given = std::clamp<int32_t>(static_cast<int32_t>(s_WorkerShare * rows + 0.5f), 1, rows);
    s_Half.shared = job;
    s_Half.context = context;
    s_Half.startY = endY - given;
    s_Half.endY = endY;
    const uint32_t from = esp_cpu_get_cycle_count();
    s_Ready.Give();
    if (first)
    {
        first(context);
    }
    if (given < rows)
    {
        job(context, 0, startY, endY - given);
    }
    const uint32_t took = esp_cpu_get_cycle_count() - from;
    s_Done.Wait(kInPlaceCycles);
    // Each core by its own clock: they do not count alike.
    const float late = static_cast<float>(took) - static_cast<float>(s_WorkerTook);
    const float whole = static_cast<float>(took) + static_cast<float>(s_WorkerTook);
    if (whole > 0.0f)
    {
        s_WorkerShare = std::clamp(s_WorkerShare + 0.1f * late / whole, 0.2f, 0.95f);
    }
    return true;
}

}  // namespace DekiEsp32::Blit

#else

namespace DekiEsp32::Blit
{

bool HasDualCoreRows()
{
    return false;
}

bool DualCoreRows(QuadBlit::RowsJob, void*, int32_t, int32_t, int32_t)
{
    return false;
}

bool SharedCoreRows(QuadBlit::SharedRowsJob, void (*)(void*), void*, int32_t, int32_t)
{
    return false;
}

}  // namespace DekiEsp32::Blit

#endif
