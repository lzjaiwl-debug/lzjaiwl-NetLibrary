// NetLibrary.cpp : 此文件包含 "main" 函数。程序执行将在此处开始并结束。
//
//

// 在包含U++头文件之前定义这些宏
#include <TimeEventAsync.hpp>
#include <HttpPostParser.hpp>
#include <thread>
#include <vector>
#include <atomic>

using namespace NetLib;

static void DemoHttpParser() {
    HttpPostParser parser;
    const std::string body = "foo=bar&x=1";
    std::string req =
        "POST /submit HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Content-Type: application/x-www-form-urlencoded\r\n";
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    req += body;

    parser.Append(req.data(), req.size());
    if (parser.IsComplete()) {
        auto r = parser.ConsumeRequest();
        if (r) {
            LOG("HTTP parsed: method=" << r->method.c_str() << " uri=" << r->uri.c_str());
            LOG("Headers count: " << r->headers.size());
            LOG("Body size: " << r->body.size());
            for (const auto &kv : r->form) {
                LOG("Form: " << kv.first.c_str() << "=" << kv.second.c_str());
            }
        }
    } else {
        LOG("Parser incomplete in demo");
    }
}

CONSOLE_APP_MAIN
{
    StdLogSetup(LOG_COUT | LOG_FILE);

    // Demo parse a single in-memory POST request
    DemoHttpParser();

    LOG("- Composing JSON using support classes");
    Json json;
    json
        ("firstName", "Andrew")
        ("secondName", "Smith")
        ("age", 28)
        ("address", Json("streetAddress", "23 3rd Street")("city", "New York"))
    ;
    JsonArray pn;
    pn << Json("type", "home")("number", "12312345")
       << Json("type", "work")("number", "87126388");
    json("phoneNumber", pn);
    DUMP(~json);
    DUMP(AsJSON(ParseJSON(~json), true));

    // Demonstrate the improved timer
    TimeEventAsync<void> timer;
    timer.TimeRun(100); // 100ms tick for stress testing

    // Simple visible tasks
    timer.CreateTask([&]{ LOG("Heartbeat 100ms"); }, 10);
    timer.CreateTask([&]{ LOG("Every 1s event"); }, 100);

    // ----- 压力测试：并发插入大量任务以触发容器扩容/移动路径 -----
    const int PRODUCER_THREADS = 4;
    const int TASKS_PER_THREAD = 50000; // 根据机器调整
    std::atomic<int> created{0};
    std::vector<std::thread> producers;
    for (int t = 0; t < PRODUCER_THREADS; ++t) {
        producers.emplace_back([&timer, &created, t]() {
            for (int i = 0; i < TASKS_PER_THREAD; ++i) {
                // 每个任务极轻量：cycle=0 表示禁用，仅触发存储/移动路径
                timer.CreateTask([=](){ /* no-op */ }, 0);
                ++created;
            }
        });
    }

    // 等待生产者完成
    for (auto &th : producers) if (th.joinable()) th.join();
    LOG("Created tasks: " << created.load());

    // 让定时器运行一段时间以覆盖 WorkerLoop 等逻辑
    int waitSeconds = 5;
    LOG("Stress running for " << waitSeconds << "s ...");
    std::this_thread::sleep_for(std::chrono::seconds(waitSeconds));

    // 停止并清理
    timer.Stop();
    LOG("Timer stopped. Exit.");

    // 等待用户确认或直接退出
    ReadStdIn();
}

// 运行程序: Ctrl + F5 或调试 >“开始执行(不调试)”菜单
// 调试程序: F5 或调试 >“开始调试”菜单

// 入门使用技巧: 
//   1. 使用解决方案资源管理器窗口添加/管理文件
//   2. 使用团队资源管理器窗口连接到源代码管理
//   3. 使用输出窗口查看生成输出和其他消息
//   4. 使用错误列表窗口查看错误
//   5. 转到“项目”>“添加新项”以创建新的代码文件，或转到“项目”>“添加现有项”以将现有代码文件添加到项目
//   6. 将来，若要再次打开此项目，请转到“文件”>“打开”>“项目”并选择 .sln 文件

