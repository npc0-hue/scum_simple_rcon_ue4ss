#include "CommandQueue.hpp"

#include <algorithm>
#include <cctype>
#include <exception>
#include <string_view>

namespace
{
    constexpr std::size_t max_exception_detail_bytes = 360;

    std::string structured_error(std::string_view code, std::string_view detail)
    {
        return "error: code=" + std::string{code} + "; detail=" + std::string{detail};
    }

    std::string sanitized_exception_detail(const char* raw)
    {
        std::string detail = raw == nullptr ? std::string{} : std::string{raw};
        std::string printable;
        printable.reserve(std::min<std::size_t>(detail.size(), max_exception_detail_bytes));

        bool pending_space = false;
        for (const unsigned char value : detail)
        {
            if (std::isspace(value) != 0)
            {
                pending_space = !printable.empty();
                continue;
            }
            if (value < 0x20 || value > 0x7e)
            {
                if (!printable.empty())
                {
                    pending_space = true;
                }
                continue;
            }
            if (pending_space && printable.size() < max_exception_detail_bytes)
            {
                printable.push_back(' ');
            }
            pending_space = false;
            if (printable.size() >= max_exception_detail_bytes)
            {
                break;
            }
            printable.push_back(static_cast<char>(value));
        }

        if (printable.empty())
        {
            return "unspecified game-thread exception";
        }
        return printable;
    }
}

namespace simple_rcon
{
    CommandQueue::CommandQueue(Executor executor) : m_executor(std::move(executor)) {}

    std::string CommandQueue::enqueue_and_wait(const std::string& command, std::chrono::milliseconds timeout)
    {
        auto task = std::make_shared<Task>();
        task->command = command;
        auto future = task->result.get_future();

        {
            std::scoped_lock lock{m_mutex};
            if (m_stopping)
            {
                return structured_error("game_thread_queue_stopped", "command queue stopped before submission");
            }
            m_tasks.push(task);
        }

        if (future.wait_for(timeout) == std::future_status::ready)
        {
            return future.get();
        }
        return structured_error("game_thread_timeout", "command timed out waiting for the game thread");
    }

    int CommandQueue::drain(int max_items)
    {
        int drained = 0;
        while (drained < max_items)
        {
            std::shared_ptr<Task> task;
            {
                std::scoped_lock lock{m_mutex};
                if (m_tasks.empty())
                {
                    break;
                }
                task = m_tasks.front();
                m_tasks.pop();
            }

            try
            {
                task->result.set_value(m_executor(task->command));
            }
            catch (const std::exception& e)
            {
                task->result.set_value(structured_error("game_thread_execution_failed", sanitized_exception_detail(e.what())));
            }
            catch (...)
            {
                task->result.set_value(structured_error("game_thread_unknown_exception", "unknown exception while executing command"));
            }
            ++drained;
        }
        return drained;
    }

    void CommandQueue::shutdown()
    {
        std::queue<std::shared_ptr<Task>> pending;
        {
            std::scoped_lock lock{m_mutex};
            m_stopping = true;
            std::swap(pending, m_tasks);
        }
        while (!pending.empty())
        {
            pending.front()->result.set_value(structured_error("game_thread_queue_stopped", "command queue stopped before execution"));
            pending.pop();
        }
    }
}
