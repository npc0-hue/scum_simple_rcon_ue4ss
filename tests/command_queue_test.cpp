#include "CommandQueue.hpp"

#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{
    void expect(bool condition, const std::string& message)
    {
        if (!condition)
        {
            throw std::runtime_error(message);
        }
    }

    std::string execute(simple_rcon::CommandQueue& queue, const std::string& command)
    {
        auto response = std::async(std::launch::async, [&] {
            return queue.enqueue_and_wait(command, std::chrono::seconds{1});
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
        while (queue.drain() == 0 && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::yield();
        }
        return response.get();
    }

    void test_success_passthrough()
    {
        simple_rcon::CommandQueue queue{[](const std::string& command) { return "ok: " + command; }};
        expect(execute(queue, "Announce hello") == "ok: Announce hello", "successful response changed");
    }

    void test_exception_is_structured_and_sanitized()
    {
        simple_rcon::CommandQueue queue{[](const std::string&) -> std::string {
            throw std::runtime_error{"outer\nexception\twith control:\x01 detail"};
        }};
        const auto response = execute(queue, "hidden command");
        expect(response == "error: code=game_thread_execution_failed; detail=outer exception with control: detail", "exception envelope was not safe: " + response);
        expect(response.find("hidden command") == std::string::npos, "exception envelope exposed the command");
    }

    void test_exception_detail_is_bounded()
    {
        simple_rcon::CommandQueue queue{[](const std::string&) -> std::string {
            throw std::runtime_error{std::string(1000, 'x')};
        }};
        const auto response = execute(queue, "command");
        const auto prefix = std::string{"error: code=game_thread_execution_failed; detail="};
        expect(response.starts_with(prefix), "bounded exception lost its structured code: " + response);
        expect(response.size() <= 512, "bounded exception exceeded the RCON detail envelope");
    }

    void test_timeout_is_structured()
    {
        simple_rcon::CommandQueue queue{[](const std::string&) { return std::string{"late"}; }};
        const auto response = queue.enqueue_and_wait("command", std::chrono::milliseconds{1});
        expect(response == "error: code=game_thread_timeout; detail=command timed out waiting for the game thread", "timeout was not structured: " + response);
        (void)queue.drain();
    }
}

int main()
{
    try
    {
        test_success_passthrough();
        test_exception_is_structured_and_sanitized();
        test_exception_detail_is_bounded();
        test_timeout_is_structured();
        std::cout << "command queue tests passed\n";
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "command queue test failed: " << e.what() << '\n';
        return 1;
    }
}
