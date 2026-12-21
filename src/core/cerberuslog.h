#ifndef CERBERUS_CORE_CERBERUSLOG_H
#define CERBERUS_CORE_CERBERUSLOG_H

#include <atomic>
#include <cstdint>
#include <string>

#include "../log.h"  // IWYU pragma: export
#include "../types.h"
#include "loggerthread.h"

namespace crb
{
    class Cerberus;

    namespace core
    {
        class CerberusLog
        {
            friend class crb::Cerberus;

           private:
            CerberusLog(const CerberusLog& other) = delete;

            LogConf m_logConf;
            LoggerThread* m_logger;
            std::atomic<bool> m_loggerFlag;

            // Terminal formatting state. All fields are present on every
            // platform so the class layout never depends on a platform macro.
            std::string m_infoForm;
            std::string m_warnForm;
            std::string m_errForm;
            std::string m_debForm;
            void* m_stdoutHandle_Windows;
            void* m_stderrHandle_Windows;
            uint8_t m_infoLogTerminalFormatting_Windows;
            uint8_t m_warningLogTerminalFormatting_Windows;
            uint8_t m_errorLogTerminalFormatting_Windows;
            uint8_t m_debugLogTerminalFormatting_Windows;

            static bool isMultiLine(const std::string& str);

            static void align(std::string& str, LogLevel logLevel, uint32_t authorLen);

            static std::string toRawLog(const std::string& str, LogLevel ll, const std::string& a,
                                        const std::string& t);

            std::string toFormattedLog(const std::string& str, LogLevel ll, const std::string& a,
                                       const std::string& t);

            bool rawLogNeeded();
            bool fileLoggerAvail();

            static FILE* stream(LogLevel ll);

            static void sysPrint(FILE* f, const std::string& str);

            static std::string authStr(const std::string& str, bool app);

           public:
            CerberusLog();

            ~CerberusLog();

            // Setup the log features
            void setup(const LogConf& parms);

            void start();

            // Stop and destroy the logger thread
            void stop();

            // Log the given string to stdout/stderr according to the specified logLevel
            void log(const std::string& str, LogLevel logLevel = LL_Info,
                     const std::string& author = std::string(), bool application = true);

            static void llDebug(const std::string& str);
        };
    }  // namespace core
}  // namespace crb

#endif  // CERBERUS_CORE_CERBERUSLOG_H
