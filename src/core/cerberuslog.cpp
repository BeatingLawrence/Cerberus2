#include "cerberuslog.h"

#include <stdio.h>

#include "../cerberus.h"
#include "../time/datetime.h"
#include "../types.h"
#include "./cerberusutils.h"

using namespace crb;
using namespace crb::core;

#define TIMESTAMP_STRING_LEN 23
#define LOGCHANNELSPEC_LEN 7  // (including spaces)
#define CERB_TAG_STR "[CERB]"

#if defined LINUX_SYSTEM || defined APPLE_SYSTEM
#include <unistd.h>
#elif defined WINDOWS_SYSTEM
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{
constexpr const char* kFormatReset = "\033[0m";

std::string parseFormdata(const LogRole& data)
{
    std::string toReturn = "\033[";

    for (auto& el : data.textFormatting)
        if (el != 0) toReturn += CerberusUtils::strPrint("%u;", el);

    if (data.foregroundColor != 0) toReturn += CerberusUtils::strPrint("%u;", data.foregroundColor);

    if (data.backgroundColor != 0) toReturn += CerberusUtils::strPrint("%u;", data.backgroundColor);

    if (toReturn.back() == ';') toReturn.pop_back();

    toReturn += 'm';
    return toReturn;
}

#ifdef WINDOWS_SYSTEM
uint8_t windowsForeground(uint8_t sgrCode)
{
    switch (sgrCode)
    {
        case TERMINAL_FOREGROUND_RED:
            return FOREGROUND_RED;
        case TERMINAL_FOREGROUND_GREEN:
            return FOREGROUND_GREEN;
        case TERMINAL_FOREGROUND_YELLOW:
            return FOREGROUND_RED | FOREGROUND_GREEN;
        case TERMINAL_FOREGROUND_BLUE:
            return FOREGROUND_BLUE;
        case TERMINAL_FOREGROUND_MAGENTA:
            return FOREGROUND_RED | FOREGROUND_BLUE;
        case TERMINAL_FOREGROUND_CYAN:
            return FOREGROUND_GREEN | FOREGROUND_BLUE;
        case TERMINAL_FOREGROUND_WHITE:
            return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE;
        default:
            return 0;
    }
}

uint8_t windowsBackground(uint8_t sgrCode)
{
    switch (sgrCode)
    {
        case TERMINAL_BACKGROUND_RED:
            return BACKGROUND_RED;
        case TERMINAL_BACKGROUND_GREEN:
            return BACKGROUND_GREEN;
        case TERMINAL_BACKGROUND_YELLOW:
            return BACKGROUND_RED | BACKGROUND_GREEN;
        case TERMINAL_BACKGROUND_BLUE:
            return BACKGROUND_BLUE;
        case TERMINAL_BACKGROUND_MAGENTA:
            return BACKGROUND_RED | BACKGROUND_BLUE;
        case TERMINAL_BACKGROUND_CYAN:
            return BACKGROUND_GREEN | BACKGROUND_BLUE;
        case TERMINAL_BACKGROUND_WHITE:
            return BACKGROUND_RED | BACKGROUND_GREEN | BACKGROUND_BLUE;
        default:
            return 0;
    }
}

uint8_t parseFormattingData_Windows(const LogRole& data)
{
    uint8_t value = windowsForeground(data.foregroundColor) | windowsBackground(data.backgroundColor);

    for (auto formatting : data.textFormatting)
    {
        if (formatting == TERMINAL_BOLD || formatting == TERMINAL_FOREGROUND_INTENSITY)
            value |= FOREGROUND_INTENSITY;
    }

    return value;
}
#endif
}  // namespace

//=============================================================================
CerberusLog::CerberusLog()
    : m_logConf(),
      m_logger(nullptr),
      m_loggerFlag(false),
      m_infoForm(),
      m_warnForm(),
      m_errForm(),
      m_debForm(),
      m_stdoutHandle_Windows(nullptr),
      m_stderrHandle_Windows(nullptr),
      m_infoLogTerminalFormatting_Windows(0),
      m_warningLogTerminalFormatting_Windows(0),
      m_errorLogTerminalFormatting_Windows(0),
      m_debugLogTerminalFormatting_Windows(0)
{
    m_logConf = Cerberus::cerberusDefaultParms().logSetup;
}
//=============================================================================
CerberusLog::~CerberusLog()
{
    if (!m_logger) return;

    m_logger->join(true);
    delete m_logger;
}
//=============================================================================
void CerberusLog::log(const std::string& str, LogLevel logLevel, const std::string& author, bool application)
{
    // loglevel check
    if ((application && logLevel > m_logConf.appLogLevel) ||
        (!application && logLevel > m_logConf.fwLogLevel))
        return;

    // author
    std::string logAuth = authStr(author, application);

    // time
    std::string time = DateTime::current().toTimeStampString();

    // multiline check
    std::string s = str;
    if (isMultiLine(s)) align(s, logLevel, static_cast<uint32_t>(logAuth.size()));

    // rawLog (no formatting)
    std::string rawLog;
    if (rawLogNeeded()) rawLog = toRawLog(s, logLevel, logAuth, time);

    // log on terminal
    if (m_logConf.colorFormatting)
    {
        sysPrint(stream(logLevel), toFormattedLog(s, logLevel, logAuth, time));
    }
    else
    {
        sysPrint(stream(logLevel), rawLog);
    }

    // file log
    if (fileLoggerAvail())
    {
        msg_ptr logMessage = Cerberus::constructMessage(CRB_MESSAGE_LOG_ID);
        logMessage->getSlotAt(0)->to<StringSlot>()->value(rawLog);
        m_logger->send(logMessage);
    }
}
//=============================================================================
void CerberusLog::llDebug(const std::string& str)
{
    sysPrint(stream(LL_Debug), toRawLog(str, LL_Debug, "", DateTime::current().toTimeStampString()));
}
//=============================================================================
void CerberusLog::setup(const LogConf& parms)
{
    m_logConf = parms;

    m_infoForm.clear();
    m_warnForm.clear();
    m_errForm.clear();
    m_debForm.clear();
    m_stdoutHandle_Windows                 = nullptr;
    m_stderrHandle_Windows                 = nullptr;
    m_infoLogTerminalFormatting_Windows    = 0;
    m_warningLogTerminalFormatting_Windows = 0;
    m_errorLogTerminalFormatting_Windows   = 0;
    m_debugLogTerminalFormatting_Windows   = 0;

#ifndef WINDOWS_SYSTEM
    if (m_logConf.colorFormatting)
    {
        // determine if wanted color formatting is actually applicable
        m_logConf.colorFormatting = (isatty(fileno(stdout)) == 1);
    }
#endif

    if (m_logConf.colorFormatting)
    {
#ifdef WINDOWS_SYSTEM
        m_stdoutHandle_Windows                 = GetStdHandle(STD_OUTPUT_HANDLE);
        m_stderrHandle_Windows                 = GetStdHandle(STD_ERROR_HANDLE);
        m_infoLogTerminalFormatting_Windows    = parseFormattingData_Windows(parms.infoRole);
        m_warningLogTerminalFormatting_Windows = parseFormattingData_Windows(parms.warningRole);
        m_errorLogTerminalFormatting_Windows   = parseFormattingData_Windows(parms.errorRole);
        m_debugLogTerminalFormatting_Windows   = parseFormattingData_Windows(parms.debugRole);
#else
        m_infoForm = parseFormdata(parms.infoRole);
        m_warnForm = parseFormdata(parms.warningRole);
        m_errForm  = parseFormdata(parms.errorRole);
        m_debForm  = parseFormdata(parms.debugRole);
#endif
    }
}
//=============================================================================
void CerberusLog::start()
{
    if (!m_logConf.fileLogConf.enable) return;

    m_logger = new LoggerThread;
    m_logger->setup(m_logConf.fileLogConf);
    m_logger->start();
    m_loggerFlag.store(true);
}
//=============================================================================
void CerberusLog::stop()
{
    if (!m_loggerFlag.load()) return;

    m_loggerFlag.store(false);

    m_logger->join(true);
    delete m_logger;
    m_logger = nullptr;
}
//=============================================================================
bool CerberusLog::isMultiLine(const std::string& str) { return CerberusUtils::contains(str, "\n"); }
//=============================================================================
void CerberusLog::align(std::string& str, LogLevel logLevel, uint32_t authorLen)
{
    uint32_t indentation = TIMESTAMP_STRING_LEN;

    (void)logLevel;
    indentation += LOGCHANNELSPEC_LEN;

    indentation += authorLen;
    std::string indentStr(indentation, ' ');
    CerberusUtils::replaceAll(str, "\n", CerberusUtils::strPrint("\n%s", indentStr.c_str()));
    str = CerberusUtils::removeBlankAfter(str);
}
//=============================================================================
std::string CerberusLog::toRawLog(const std::string& str, LogLevel ll, const std::string& a,
                                  const std::string& t)
{
    switch (ll)
    {
        case LL_Info:
            return CerberusUtils::strPrint("%s [INF] %s%s", t.c_str(), a.c_str(), str.c_str());

        case LL_Warning:
            return CerberusUtils::strPrint("%s [WRN] %s%s", t.c_str(), a.c_str(), str.c_str());

        case LL_Error:
            return CerberusUtils::strPrint("%s [ERR] %s%s", t.c_str(), a.c_str(), str.c_str());

        case LL_Debug:
            return CerberusUtils::strPrint("%s [DBG] %s%s", t.c_str(), a.c_str(), str.c_str());

        default:
            break;
    }

    return "";
}
//=============================================================================
std::string CerberusLog::toFormattedLog(const std::string& str, LogLevel ll, const std::string& a,
                                        const std::string& t)
{
#ifdef WINDOWS_SYSTEM
    return toRawLog(str, ll, a, t);
#else
    switch (ll)
    {
        case LL_Debug:
            return CerberusUtils::strPrint("%s%s [%sDBG%s] %s%s", kFormatReset, t.c_str(), m_debForm.c_str(),
                                           kFormatReset, a.c_str(), str.c_str());

        case LL_Info:
            return CerberusUtils::strPrint("%s%s [%sINF%s] %s%s", kFormatReset, t.c_str(), m_infoForm.c_str(),
                                           kFormatReset, a.c_str(), str.c_str());

        case LL_Error:
            return CerberusUtils::strPrint("%s%s [%sERR%s] %s%s", kFormatReset, t.c_str(), m_errForm.c_str(),
                                           kFormatReset, a.c_str(), str.c_str());

        case LL_Warning:
            return CerberusUtils::strPrint("%s%s [%sWRN%s] %s%s", kFormatReset, t.c_str(), m_warnForm.c_str(),
                                           kFormatReset, a.c_str(), str.c_str());

        default:
            break;
    }
#endif

    return "";
}
//=============================================================================
// tell if unformatted log string is needed right now
bool CerberusLog::rawLogNeeded() { return (!m_logConf.colorFormatting || fileLoggerAvail()); }
//=============================================================================
bool CerberusLog::fileLoggerAvail()
{
    if (m_loggerFlag.load())
        if (!m_logger->isFailed()) return true;

    return false;
}
//=============================================================================
FILE* CerberusLog::stream(LogLevel ll)
{
    if (ll == LL_Debug || ll == LL_Error) return stderr;
    return stdout;
}
//=============================================================================
void CerberusLog::sysPrint(FILE* f, const std::string& str) { fprintf(f, "%s\n", str.c_str()); }
//=============================================================================
std::string CerberusLog::authStr(const std::string& str, bool app)
{
    if (str.empty())
    {
        if (app)
            return "";
        else
            return CERB_TAG_STR " ";
    }
    else
    {
        if (app)
        {
            return std::string("[").append(str).append("] ");
        }
        else
            return std::string(CERB_TAG_STR " [").append(str).append("] ");
    }
}
//=============================================================================
