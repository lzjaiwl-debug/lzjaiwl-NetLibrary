#pragma once
#include <config.h>
#include <functional>
#include <type_traits>
#ifdef _WIN32
    #include <windows.h>
#else
    #include <thread>
    #include <condition_variable>
    #include <chrono>
    #include <mutex>
#endif

// TimerTask 模板：TPayload 为 void 时无附带数据，否则携带类型为 TPayload 的 data。


// specialization for non-void payload
template <typename TPayload>
struct TimerTask : Moveable<TimerTask<TPayload>> {
    Event<> fn;
    TPayload data;
    int value = 0;
    int cycle = -1;

    TimerTask() = default;
    TimerTask(Event<> cb, int c, TPayload d) : fn(std::move(cb)), data(std::move(d)), value(0), cycle(c) {}

    TimerTask(TimerTask&&) noexcept = default;
    TimerTask& operator=(TimerTask&&) noexcept = default;
    TimerTask(const TimerTask&) = default;
    TimerTask& operator=(const TimerTask&) = default;

    void PerformTasks() {
        if (cycle <= 0) return;
        if (++value >= cycle) {
            try {
                if (fn) fn();
            }
            catch (...) {}
            value = 0;
        }
    }
};
template <>
struct TimerTask<void> : Moveable<TimerTask<void>>{
    Event<> fn;
    int value = 0;    // 记录几个心跳周期
    int cycle = -1;   // 设定几个心跳周期执行一次; <=0 means disabled

    TimerTask() = default;
    TimerTask(Event<> cb, int c) : fn(std::move(cb)), value(0), cycle(c) {}

    TimerTask(TimerTask&&) noexcept = default;
    TimerTask& operator=(TimerTask&&) noexcept = default;
    TimerTask(const TimerTask&) = default;
    TimerTask& operator=(const TimerTask&) = default;

    void PerformTasks() {
        if (cycle <= 0) return;
        if (++value >= cycle) {
            try {
                if (fn) fn();
            }
            catch (...) {}
            value = 0;
        }
    }
};
// TimeEventAsync 模板：TPayload 默认为 void（无附带数据）
// 若需为所有任务存放同一类型数据，使用 TimeEventAsync<MyData>.
template <typename TPayload = void>
class TimeEventAsync {
    typedef TimeEventAsync CLASSNAME;
public:
    TimeEventAsync() : running(false), interval_ms(0)
#ifdef _WIN32
        , hTimer(NULL), stopEvent(NULL)
#endif
    {}

    ~TimeEventAsync() { Stop(); }

    // Start the timer with given interval in milliseconds
    void TimeRun(int64 milliseconds) {
        Mutex::Lock __(control_mutex);
        if (running) return;
        interval_ms = milliseconds;
#ifdef _WIN32
        // create stop event
        stopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
        if (!stopEvent) return;

        // create waitable timer
        hTimer = ::CreateWaitableTimer(NULL, FALSE, NULL);
        if (!hTimer) {
            CloseHandle(stopEvent);
            stopEvent = NULL;
            return;
        }

        // set relative due time using 100-ns intervals (negative for relative)
        LARGE_INTEGER liDueTime;
        liDueTime.QuadPart = -static_cast<LONGLONG>(milliseconds * 10000LL);

        // Set periodic timer with period = milliseconds
        if (!::SetWaitableTimer(hTimer, &liDueTime, static_cast<LONG>(milliseconds), NULL, NULL, FALSE)) {
            CloseHandle(hTimer);
            hTimer = NULL;
            CloseHandle(stopEvent);
            stopEvent = NULL;
            return;
        }

        running = true;
        worker.Run(THISFN(WorkerLoop));
#else
        running = true;
        {
            std::lock_guard<std::mutex> lk(control_mutex_std);
            worker_thread = std::thread([this]() { WorkerLoop(); });
        }
#endif
    }

    // Stop the timer and wait for the worker to exit
    void Stop() {
        {
            Mutex::Lock __(control_mutex);
            if (!running) return;
            running = false;
        }
#ifdef _WIN32
        if (stopEvent)
            SetEvent(stopEvent);
        if (hTimer) {
            CancelWaitableTimer(hTimer);
        }
        if (worker.IsST())
            worker.Wait();
        if (hTimer) { CloseHandle(hTimer); hTimer = NULL; }
        if (stopEvent) { CloseHandle(stopEvent); stopEvent = NULL; }
#else
        {
            std::lock_guard<std::mutex> lk(control_mutex_std);
            cv_stop.notify_all();
        }
        if (worker_thread.joinable()) worker_thread.join();
#endif
        // clear tasks safely
        Mutex::Lock __(tasks_mutex);
        tasks.clear();
    }

    // CreateTask overloads:
    // - 如果 TPayload == void，使用此版本添加无数据任务
    template <typename U = TPayload>
    std::enable_if_t<std::is_void<U>::value, void>
    CreateTask(Event<> cb, int cycle) {
        Mutex::Lock __(tasks_mutex);
        tasks.push_back({ std::move(cb), cycle });
    }

    // - 如果 TPayload != void，使用此版本添加带数据任务
    template <typename U = TPayload>
    std::enable_if_t<!std::is_void<U>::value, void>
    CreateTask(Event<> cb, int cycle, U payload) {
        Mutex::Lock __(tasks_mutex);
        tasks.push_back({ std::move(cb), cycle, std::move(payload) });
    }

private:
    Vector<TimerTask<TPayload>> tasks;
    Mutex tasks_mutex;

    std::atomic<bool> running;
    int64 interval_ms;

#ifdef _WIN32
    Thread worker;
    Mutex control_mutex;
    ConditionVariable cv;
    HANDLE hTimer;
    HANDLE stopEvent;
#else
    // portable members for Linux
    std::thread worker_thread;
    std::mutex control_mutex_std;
    std::condition_variable cv_stop;
#endif

    void WorkerLoop() {
#ifdef _WIN32
        HANDLE handles[2] = { hTimer, stopEvent };
        while (running) {
            DWORD idx = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            if (idx == WAIT_OBJECT_0 + 1) { // stopEvent
                break;
            }
            if (idx == WAIT_OBJECT_0) { // hTimer signaled
                // Update task state under lock but collect callbacks to run outside lock.
                Vector<Event<>> callbacks;
                {
                    Mutex::Lock __(tasks_mutex);
                    for (auto& t : tasks) {
                        if (t.cycle <= 0) continue;
                        if (++t.value >= t.cycle) {
                            if (t.fn)
                                callbacks.Add(t.fn);
                            t.value = 0;
                        }
                    }
                }

                for (auto& cb : callbacks) {
                    try { cb(); }
                    catch (...) {}
                }
            }
            else {
                // wait failed or abandoned, break to be safe
                break;
            }
        }
#else
        std::unique_lock<std::mutex> lk(control_mutex_std);
        while (running) {
            auto timeout = std::chrono::milliseconds(interval_ms > 0 ? interval_ms : 1);
            cv_stop.wait_for(lk, timeout, [this]() { return !running.load(); });
            if (!running) break;

            Vector<Event<>> callbacks;
            {
                Mutex::Lock __(tasks_mutex);
                for (auto& t : tasks) {
                    if (t.cycle <= 0) continue;
                    if (++t.value >= t.cycle) {
                        if (t.fn)
                            callbacks.Add(t.fn);
                        t.value = 0;
                    }
                }
            }

            for (auto& cb : callbacks) {
                try { cb(); }
                catch (...) {}
            }
        }
#endif
    }
};