#ifndef _ERROR_HANDLING_H
#define _ERROR_HANDLING_H

namespace Example
{
    /// The app-wide error and log hooks: dmq::SetErrorHandler() and dmq::SetLogHandler()
    /// @return true if the handler saw both expected reports (THREAD/QUEUE_DROPPED and
    /// THREAD/NOT_RUNNING) and the log handler captured the warning lines.
    bool ErrorHandlingExample();
}

#endif
