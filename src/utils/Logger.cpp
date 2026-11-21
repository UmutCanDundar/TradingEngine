#include "Logger.h"
#include "config_utils.h"

#include <thread>

void Logger::Init(const std::filesystem::path& filename)
{
   if (instance_ != nullptr)
      return;

   spdlog::init_thread_pool(8192, 1, []() { configure_affinity(15); });

   auto file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(filename.string(), false);

   instance_ = std::make_shared<spdlog::async_logger>(
       "async_logger",                               // logger's name
       file_sink,                                    // single sink
       spdlog::thread_pool(),                        // thread pool (global)
       spdlog::async_overflow_policy::overrun_oldest 
   );

   instance_->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [%s:%# %!] %v");
   instance_->set_level(spdlog::level::info);
   instance_->flush_on(spdlog::level::err);      
   spdlog::flush_every(std::chrono::seconds(1)); 
}
