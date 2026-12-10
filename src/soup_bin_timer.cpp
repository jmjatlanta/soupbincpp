#include "soup_bin_timer.h"
#include <chrono>

Timer::Timer(TimerListener* listener, uint64_t msBeforeFire, uint64_t currentTimeMs)
        : lastTimeMs(currentTimeMs), msBeforeFire(msBeforeFire), listener(listener)
{
    timerThread = std::thread(&Timer::run, this);
}

Timer::~Timer()
{
    stop();
}

void Timer::stop()
{
    {
        std::scoped_lock lock(cv_mutex);
        shuttingDown = true;
    }
    cv.notify_all();
    if (timerThread.joinable())
        timerThread.join();
}

void Timer::run()
{
    // run continually, firing approx every msBeforeFire
    while (true)
    {
        wait_until(lastTimeMs + msBeforeFire);
        {
            std::scoped_lock lock(cv_mutex);
            if (shuttingDown)
                return;
        }
        if (check())
            reset();
    }
}

bool Timer::check()
{
    // get current time, fire if needed
    uint64_t time = Timer::get_time();
    uint64_t last = lastTimeMs;
    if (time >= last && time - last >= msBeforeFire)
    {
        listener->OnTimer(time - last);
        return true;
    }
    return false;
}

/***
 * blocks until a specific time, or until stop() is called
 * @param specificTime when to return
 */
void Timer::wait_until(uint64_t specificTime)
{
    uint64_t now = Timer::get_time();
    std::unique_lock<std::mutex> lock(cv_mutex);
    if (now < specificTime)
        cv.wait_for(lock, std::chrono::milliseconds(specificTime - now), [this]() { return shuttingDown; });
}

void Timer::reset()
{
    lastTimeMs = Timer::get_time();
}

/***
 * @returns the current time in ms
 */
uint64_t Timer::get_time()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
}
