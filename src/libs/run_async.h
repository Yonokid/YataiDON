#pragma once
#include <future>
#include <memory>
#include <system_error>
#include <type_traits>
#include <utility>

// std::async that does the work here and now where the system has no thread left, instead of throwing.
template<class Work>
auto run_async(Work&& work) {
    using Result = std::invoke_result_t<std::decay_t<Work>&>;
    const auto shared = std::make_shared<std::decay_t<Work>>(std::forward<Work>(work));
    try {
        return std::async(std::launch::async, [shared]() -> Result { return (*shared)(); });
    } catch (const std::system_error&) {
        std::packaged_task<Result()> now([shared]() -> Result { return (*shared)(); });
        std::future<Result> result = now.get_future();
        now();
        return result;
    }
}
