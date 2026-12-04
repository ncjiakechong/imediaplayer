/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    ilog.cpp
/// @brief   defines a simple logging subsystem
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#include <cstdio>
#include <cstring>

#include "core/io/ilog.h"
#include "core/utils/idatetime.h"
#include "core/thread/ithread.h"
#include "core/thread/iatomiccounter.h"
#include "core/kernel/icoreapplication.h"
#include "core/kernel/ideadlinetimer.h"

namespace iShell {

static inline const char* ilog_path_basename(const char* file_name)
{
    const char* index_slash = IX_NULLPTR;
    const char* index_backlash = IX_NULLPTR;
    const char* base = file_name;
    do {
        if( *base == '/' )
            index_slash = base;

        if( *base == '\\' )
            index_backlash = base;
    } while(*base++);

    base = index_slash;
    if (index_backlash > base)
        base = index_backlash;

    if (base)
        return base + 1;

    return file_name;
}

static bool ilog_default_filter(void*, const char*, iLogLevel level)
{
    if (level <= ILOG_DEBUG)
        return true;

    return false;
}

static void ilog_default_set_threshold(void*, const char* patterns, bool reset)
{
    IX_UNUSED(patterns);
    IX_UNUSED(reset);
}

static void ilog_default_meta_callback(void*, const char* tag, iLogLevel level, const char* file, const char* function, int line, const char* msg, int)
{
    static const char log_level_arr[ILOG_LEVEL_MAX] = {'E', 'W', 'N', 'I', 'D', 'V'};
    char cur_level = '-';

    if ((0 <= level) && (level < ILOG_LEVEL_MAX)) {
        cur_level = log_level_arr[level];
    }

    /* __FILE__ might be a file name or an absolute path or a
     * relative path, irrespective of the exact compiler used,
     * in which case we want to shorten it to the filename for
     * readability. */
    if (file[0] == '.' || file[0] == '/' || file[0] == '\\' || (file[0] != '\0' && file[1] == ':')) {
        file = ilog_path_basename (file);
    }

    char meta_buf[256] = {0};
    iTime current = iDateTime::currentDateTime().time();
    snprintf(meta_buf, sizeof(meta_buf), "%02d:%02d:%02d:%03d %5lld %5d %s:%c %s:%d:%s",
                    current.hour(), current.minute(), current.second(), current.msec(),
                    (long long int)iCoreApplication::applicationPid(), iThread::currentThreadId(),
                    tag, cur_level, file, line, function);

    fprintf(stdout, "%s %s\n", meta_buf, msg);
    fflush(stdout);
}

static void ilog_default_data_callback(void*, const char* tag, iLogLevel level, const char* file, const char* function, int line, const void* msg, int size)
{
    static const char log_level_arr[ILOG_LEVEL_MAX] = {'E', 'W', 'N', 'I', 'D', 'V'};
    char cur_level = '-';

    if ((0 <= level) && (level < ILOG_LEVEL_MAX)) {
        cur_level = log_level_arr[level];
    }

    /* __FILE__ might be a file name or an absolute path or a
     * relative path, irrespective of the exact compiler used,
     * in which case we want to shorten it to the filename for
     * readability. */
    if (file[0] == '.' || file[0] == '/' || file[0] == '\\' || (file[0] != '\0' && file[1] == ':')) {
        file = ilog_path_basename (file);
    }

    int  meta_len = 0;
    char meta_buf[128];
    const uchar* data = static_cast<const uchar*>(msg);
    iTime current = iDateTime::currentDateTime().time();
    meta_len = snprintf(meta_buf, sizeof(meta_buf), "%02d:%02d:%02d:%03d %5lld %5d %s:%c %s:%d:%s ",
                    current.hour(), current.minute(), current.second(), current.msec(),
                    (long long int)iCoreApplication::applicationPid(), iThread::currentThreadId(),
                    tag, cur_level, file, line, function);

    int limit_len = std::min(4, size);
    for (int idx = 0; idx < limit_len && (meta_len < static_cast<int>(sizeof(meta_buf))); ++idx) {
        meta_len = snprintf(meta_buf + meta_len, sizeof(meta_buf) - meta_len, "0x%hhx ", data[idx]) + meta_len;
    }

    if (size > 8 && (meta_len < static_cast<int>(sizeof(meta_buf)))) {
        meta_len = snprintf(meta_buf + meta_len, sizeof(meta_buf) - meta_len, "... ") + meta_len;
    }

    --meta_len;
    limit_len = std::min(4, size - limit_len);
    for (int idx = 0; idx < limit_len && (meta_len < static_cast<int>(sizeof(meta_buf))); ++idx) {
        meta_len = snprintf(meta_buf + meta_len, sizeof(meta_buf) - meta_len, " 0x%hhx", data[size - limit_len + idx]) + meta_len;
    }

    fprintf(stdout, "%s\n", meta_buf);
    fflush(stdout);
}

iLogTarget iLogger::s_target = {IX_NULLPTR, &ilog_default_set_threshold, &ilog_default_filter, &ilog_default_meta_callback, &ilog_default_data_callback};

// Each tag has one budget, a fixed window of burst lines per interval. Warnings and errors always go
// out. They spend the budget that lines below a warning opened for their tag, which leaves less of
// it for those lines, but never open one. A process that logs nothing below a warning, such as a
// release build, thus opens no budget, and its warnings and errors go out after a lookup that finds
// none. The table is never locked and never shrinks; a tag that finds no free slot is not limited.
static const int RATE_SLOTS = 256;           // a power of two, far above the number of tags
static const int RATE_PROBES = 16;
static const int RATE_TAG_SIZE = 16;        // a tag has at most 15 bytes; longer ones are told apart by their first 15
static const int RATE_COUNT_BITS = 20;
static const xuint64 RATE_COUNT_MASK = (static_cast<xuint64>(1) << RATE_COUNT_BITS) - 1;
static const xuint64 RATE_FREE = 0;
static const xuint64 RATE_CLAIMING = 1;
static const int RATE_CLAIM_WAITS = 1000;    // yields granted to a thread publishing a new budget

struct iLogBudget
{
    iLogBudget() { tag[0] = '\0'; }

    iAtomicCounter<xuint64> key;        ///< RATE_FREE, RATE_CLAIMING, or the hash of tag
    iAtomicCounter<xuint64> window;     ///< Window start in ms << RATE_COUNT_BITS, plus the lines counted in it
    iAtomicCounter<xuint64> dropped;    ///< Dropped lines not reported yet
    char                    tag[RATE_TAG_SIZE];  ///< Written before key is published
};

struct iLogRateLimiter
{
    iLogRateLimiter() : interval(5000), burst(50), lastSweep(0) {}

    iAtomicCounter<int>    interval;    ///< ms
    iAtomicCounter<int>    burst;
    iAtomicCounter<xint64> lastSweep;
    iLogBudget             budgets[RATE_SLOTS];
};

static iLogRateLimiter& rateLimiter()
{
    // Built on first use, so lines from static constructors find it ready
    static iLogRateLimiter limiter;
    return limiter;
}

static xint64 rateLimitNow()
{
    return iDeadlineTimer::current(CoarseTimer).deadlineNSecs() / (1000LL * 1000LL);
}

/// A window ends after interval; setRateLimit() ends all of them by setting them to 0
static bool windowIsOver(xuint64 window, xint64 now, int interval)
{
    const xint64 start = static_cast<xint64>(window >> RATE_COUNT_BITS);
    return (now - start) >= interval;
}

static xuint64 budgetKey(const char* tag)
{
    xuint64 hash = 14695981039346656037ULL;  // FNV-1a
    for (int i = 0; (i < RATE_TAG_SIZE - 1) && tag[i]; ++i) {
        hash ^= static_cast<unsigned char>(tag[i]);
        hash *= 1099511628211ULL;
    }
    return (hash > RATE_CLAIMING) ? hash : (hash + 2);
}

/// The budget of tag; with open a missing one is created
static iLogBudget* findBudget(iLogRateLimiter& limiter, const char* tag, bool open)
{
    const xuint64 key = budgetKey(tag);
    for (int probe = 0; probe < RATE_PROBES; ++probe) {
        iLogBudget& budget = limiter.budgets[(key + probe) & (RATE_SLOTS - 1)];
        xuint64 current = budget.key.value();
        if (RATE_FREE == current) {
            // Slots are taken in probe order and never freed, so no tag lies past a free one
            if (!open)
                return IX_NULLPTR;

            if (budget.key.testAndSet(RATE_FREE, RATE_CLAIMING, current)) {
                std::strncpy(budget.tag, tag, RATE_TAG_SIZE - 1);
                budget.tag[RATE_TAG_SIZE - 1] = '\0';
                budget.key = key;
                return &budget;
            }
        }

        // A line that only looks a budget up goes uncounted rather than wait for one being opened
        if ((RATE_CLAIMING == current) && !open)
            continue;

        // The claimer publishes the key right after copying the tag; passing the slot over could
        // give a tag that threads first log at the same time a second budget
        for (int wait = 0; (RATE_CLAIMING == current) && (wait < RATE_CLAIM_WAITS); ++wait) {
            iThread::yieldCurrentThread();
            current = budget.key.value();
        }
        if (RATE_CLAIMING == current)
            return IX_NULLPTR;

        if ((key == current) && (0 == std::strncmp(budget.tag, tag, RATE_TAG_SIZE - 1)))
            return &budget;
    }

    return IX_NULLPTR;
}

static xuint64 takeDropped(iLogBudget& budget)
{
    xuint64 dropped = budget.dropped.value();
    while (dropped && !budget.dropped.testAndSet(dropped, 0, dropped)) {}
    return dropped;
}

/// The report is a warning, so no limit holds it back
static void reportDropped(const iLogTarget& target, const iLogBudget& budget, xuint64 dropped, int interval, int burst)
{
    if (!dropped || !target.filter(target.user_data, budget.tag, ILOG_WARN))
        return;

    char message[128];
    int length = snprintf(message, sizeof(message), "Suppressed %llu lines over the limit of %d per %d ms",
                          static_cast<unsigned long long>(dropped), burst, interval);
    if (length < 0)
        return;
    if (length >= static_cast<int>(sizeof(message)))
        length = static_cast<int>(sizeof(message)) - 1;

    target.metaCallback(target.user_data, budget.tag, ILOG_WARN, __FILE__, "rateLimit", __LINE__, message, length);
}

/// Reports the budgets whose window closed with lines dropped but no line of their own since
static void reportQuietBudgets(const iLogTarget& target, iLogRateLimiter& limiter, xint64 now, int interval, int burst)
{
    xint64 last = limiter.lastSweep.value();
    if (((now - last) < interval) || !limiter.lastSweep.testAndSet(last, now))
        return;

    for (int i = 0; i < RATE_SLOTS; ++i) {
        iLogBudget& budget = limiter.budgets[i];
        if ((budget.key.value() <= RATE_CLAIMING) || !budget.dropped.value())
            continue;

        if (windowIsOver(budget.window.value(), now, interval))
            reportDropped(target, budget, takeDropped(budget), interval, burst);
    }
}

/// Whether a line of tag at level may go out now; first reports what the window it closes dropped.
/// Warnings and errors always go out, and count while the budget their tag already has lasts.
static bool admitLine(const iLogTarget& target, const char* tag, iLogLevel level)
{
    iLogRateLimiter& limiter = rateLimiter();
    const int interval = limiter.interval.value();
    const int burst = limiter.burst.value();
    if ((interval <= 0) || (burst <= 0))
        return true;

    // Only lines below a warning open a budget; a line whose tag has none goes out uncounted
    const bool severe = (level <= ILOG_WARN);
    iLogBudget* budget = findBudget(limiter, tag ? tag : "", !severe);
    if (!budget)
        return true;

    const xint64 now = rateLimitNow();
    reportQuietBudgets(target, limiter, now, interval, burst);

    xuint64 window = budget->window.value();
    for (;;) {
        const bool opens = windowIsOver(window, now, interval);
        xuint64 next = window + 1;
        if (opens) {
            next = (static_cast<xuint64>(now) << RATE_COUNT_BITS) | 1;
        } else if ((window & RATE_COUNT_MASK) >= static_cast<xuint64>(burst)) {
            // Past the budget warnings and errors go out uncounted, so the count never runs into the window start
            if (severe)
                return true;

            ++budget->dropped;
            return false;
        }

        if (budget->window.testAndSet(window, next, window)) {
            if (opens)
                reportDropped(target, *budget, takeDropped(*budget), interval, burst);
            return true;
        }
    }
}

void iLogger::setRateLimit(int intervalMs, int burst)
{
    iLogRateLimiter& limiter = rateLimiter();
    const int previousInterval = limiter.interval.value();
    const int previousBurst = limiter.burst.value();

    const bool off = (intervalMs <= 0) || (burst <= 0);
    limiter.interval = off ? 0 : intervalMs;
    limiter.burst = off ? 0 : std::min(burst, static_cast<int>(RATE_COUNT_MASK));

    for (int i = 0; i < RATE_SLOTS; ++i) {
        iLogBudget& budget = limiter.budgets[i];
        if (budget.key.value() <= RATE_CLAIMING)
            continue;

        // Counting starts afresh under a new limit; a line counted meanwhile retries on the reset window
        budget.window = 0;
        // Once off, no later line would report what the old limit dropped
        if (off && (previousInterval > 0) && (previousBurst > 0))
            reportDropped(s_target, budget, takeDropped(budget), previousInterval, previousBurst);
    }
}

iLogTarget iLogger::setDefaultTarget(const iLogTarget& target)
{
    iLogTarget oldTarget = s_target;

    if (!target.setThreshold || !target.filter || !target.metaCallback || !target.dataCallback) {
        s_target.user_data = IX_NULLPTR;
        s_target.filter = &ilog_default_filter;
        s_target.setThreshold = &ilog_default_set_threshold;
        s_target.metaCallback = &ilog_default_meta_callback;
        s_target.dataCallback = &ilog_default_data_callback;
        return oldTarget;
    }

    s_target.filter = target.filter;
    s_target.user_data = target.user_data;
    s_target.setThreshold = target.setThreshold;
    s_target.metaCallback = target.metaCallback;
    s_target.dataCallback = target.dataCallback;
    return oldTarget;
}

void iLogger::setThreshold(const char* patterns, bool reset)
{
    s_target.setThreshold(s_target.user_data, patterns, reset);
}

iLogger::iLogger()
    : m_tags(IX_NULLPTR)
    , m_file(IX_NULLPTR)
    , m_function(IX_NULLPTR)
    , m_level(ILOG_VERBOSE)
    , m_line(0)
{
}

iLogger::~iLogger()
{
}

bool iLogger::start(const char *tag, iLogLevel level, const char* file, const char* function, int line)
{
    // A refused line leaves end() nothing to send
    m_file = IX_NULLPTR;
    if (!s_target.filter(s_target.user_data, tag, level))
        return false;

    if (!admitLine(s_target, tag, level))
        return false;

    m_tags = tag;
    m_file = file;
    m_line = line;
    m_level = level;
    m_function = function;
    m_buff.reserve(256);
    return true;
}

void iLogger::end()
{
    if (!m_file)
        return;

    s_target.metaCallback(s_target.user_data, m_tags, m_level, m_file, m_function, m_line, m_buff.data(), m_buff.size());
}

void iLogger::asprintf(const char* tag, iLogLevel level, const char* file, const char* function, int line, const char *format, ...)
{
    if (!s_target.filter(s_target.user_data, tag, level))
        return;

    if (!admitLine(s_target, tag, level))
        return;

    va_list ap;
    char log_buf[128];
    va_start(ap, format);
    int log_len = vsnprintf(log_buf, sizeof(log_buf), format, ap);
    va_end(ap);

    if (log_len < 0)
        return;
    if (log_len >= static_cast<int>(sizeof(log_buf)))
        log_len = static_cast<int>(sizeof(log_buf)) - 1;

    s_target.metaCallback(s_target.user_data, tag, level, file, function, line, log_buf, log_len);
}

void iLogger::binaryData(const char* tag, iLogLevel level, const char* file, const char* function, int line, const void* data, int size)
{
    if (!s_target.filter(s_target.user_data, tag, level))
        return;

    if (!admitLine(s_target, tag, level))
        return;

    s_target.dataCallback(s_target.user_data, tag, level, file, function, line, data, size);
}

void iLogger::append(bool value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + sizeof(bool));

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%hhd", static_cast<char>(value));
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(char value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + sizeof(char));

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%c", value);
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(unsigned char value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + sizeof(char));

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%c", value);
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(short value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(short) << 2));

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%hd", value);
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(unsigned short value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(unsigned short) << 2));

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%hu", value);
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(int value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(int) << 2));

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%d", value);
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(unsigned int value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(unsigned int) << 2));

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%u", value);
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(long value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(long) << 2));

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%ld", value);
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(unsigned long value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(unsigned long) << 2));

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%lu", value);
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(long long value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(long long) << 2));

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%lld", value);
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(unsigned long long value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(unsigned long long) << 2));

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%llu", value);
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(iHexUInt8 value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(unsigned char) << 1) + 2);

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "0x%hhx", static_cast<unsigned char>(value.value));
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(iHexUInt16 value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(unsigned short) << 1) + 2);

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "0x%hx", static_cast<unsigned short>(value.value));
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(iHexUInt32 value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(unsigned int) << 1) + 2);

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "0x%x", static_cast<unsigned int>(value.value));
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(iHexUInt64 value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(unsigned long long) << 1) + 2);

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "0x%llx", static_cast<unsigned long long>(value.value));
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(float value)
{
    append(double(value));
}

void iLogger::append(double value)
{
    int backup_size = m_buff.size();
    int backup_cap = m_buff.capacity();

    char* buff = m_buff.data();
    int value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%f", value);
    m_buff.resize(backup_size + value_len);

    if (backup_cap < (backup_size + value_len)) {
        buff = m_buff.data();
        snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%f", value);
    }
}

void iLogger::append(const void* value)
{
    int value_len = 0;
    int backup_size = m_buff.size();
    m_buff.resize(backup_size + (sizeof(void*) << 1) + 2);

    char* buff = m_buff.data();
    value_len = snprintf(buff + backup_size, m_buff.capacity() - backup_size, "%p", value);
    m_buff.resize(backup_size + value_len);
}

void iLogger::append(const iChar& value)
{
    iByteArray tmpValue = value.decomposition().toUtf8();
    m_buff.append(tmpValue.data(), tmpValue.size());
}

void iLogger::append(const iString& value)
{
    iByteArray tmpValue = value.toUtf8();
    m_buff.append(tmpValue.data(), tmpValue.size());
}

void iLogger::append(const iStringView& value)
{
    iByteArray tmpValue = value.toUtf8();
    m_buff.append(tmpValue.data(), tmpValue.size());
}

void iLogger::append(const iLatin1StringView& value)
{
    m_buff.append(value.data(), value.size());
}

void iLogger::append(const char* value)
{
    m_buff.append(value);
}

iLogger& operator<<(iLogger& logger, bool value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, char value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, unsigned char value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, short value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, unsigned short value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, int value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, unsigned int value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, long value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, unsigned long value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, long long value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, unsigned long long value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, iHexUInt8 value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, iHexUInt16 value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, iHexUInt32 value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, iHexUInt64 value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, float value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, double value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, const iChar& value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, const char* value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, const wchar_t* value)
{
    logger.append(iString::fromWCharArray(value));
    return logger;
}

iLogger& operator<<(iLogger& logger, const std::string& value)
{
    logger.append(iString::fromStdString(value));
    return logger;
}

iLogger& operator<<(iLogger& logger, const std::wstring& value)
{
    logger.append(iString::fromStdWString(value));
    return logger;
}

#ifdef IX_HAVE_CXX11
iLogger& operator<<(iLogger& logger, const char16_t* value)
{
    logger.append(iString::fromUtf16(value));
    return logger;
}

iLogger& operator<<(iLogger& logger, const char32_t* value)
{
    logger.append(iString::fromUcs4(value));
    return logger;
}

iLogger& operator<<(iLogger& logger, const std::u16string& value)
{
    logger.append(iString::fromStdU16String(value));
    return logger;
}

iLogger& operator<<(iLogger& logger, const std::u32string& value)
{
    logger.append(iString::fromStdU32String(value));
    return logger;
}
#endif

iLogger& operator<<(iLogger& logger, const iString& value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, const iStringView& value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, const iLatin1StringView& value)
{
    logger.append(value);
    return logger;
}

iLogger& operator<<(iLogger& logger, const void* value)
{
    logger.append(value);
    return logger;
}

} // namespace iShell
