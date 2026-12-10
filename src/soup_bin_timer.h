#pragma once
#include <atomic>
#include <cstdint>
#include <thread>
#include <condition_variable>
#include <mutex>

class TimerListener
{
    public:
    virtual ~TimerListener() = default;
    /***
     * Called on the timer's own thread, so implementations must be thread safe
     */
    virtual void OnTimer(uint64_t msSince) = 0;
};

class Timer
{
    public:
    Timer(TimerListener* listener, uint64_t msBeforeFire, uint64_t currentTimeMs);
    ~Timer();
    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;

    void reset(); // reset timer
    /****
     * @brief stop the timer thread. After this returns the listener will not be called again.
     * Safe to call more than once, but not from within OnTimer
     */
    void stop();
    /****
     * @brief check to see if the timer has expired, does callback if necessary
     * @return true if callback called
     */
    bool check();
    static uint64_t get_time(); // get current time in ms

    private:
    void run();                              // the body of the timer thread
    void wait_until(uint64_t specifiedTime); // blocks until a specified time or stop()

    std::atomic<uint64_t> lastTimeMs; // the last time we were reset
    const uint64_t msBeforeFire;      // how long each wait time should be
    TimerListener* listener;          // the callback
    bool shuttingDown = false;        // guarded by cv_mutex
    std::mutex cv_mutex;              // a mutex so we can control the condition variable
    std::condition_variable cv;       // speeds shutdown
    std::thread timerThread;          // waits and fires the callback, declared last so it starts after the rest
};
