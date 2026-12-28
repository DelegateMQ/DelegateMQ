/// @file
/// @brief Implement the proactor design pattern using delegates.

#include "Proactor.h"
#include "delegate-mq/DelegateMQ.h"
#include <iostream>
#include <filesystem>
#include <fstream>
#include <string>
#include <future>
#include <functional>
#include <memory>
#include <chrono>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;

namespace Example
{
    // Abstract completion handler interface
    class CompletionHandler {
    public:
        virtual ~CompletionHandler() = default;
        virtual void handleCompletion(const std::string& result) = 0;
    };

    // Proactor class that initiates asynchronous operations
    class Proactor {
    public:
        Proactor() : m_fileThread("FileThread") { 
            m_fileThread.CreateThread();
        }

        ~Proactor() {
            m_fileThread.ExitThread();
        }

        // Asynchronous file read operation
        void asyncReadFile(const std::string& filename, std::shared_ptr<CompletionHandler> handler) {
            // Simulating an asynchronous file read operation using m_fileThread thread 
            MakeDelegate(this, &Proactor::readFile, m_fileThread).AsyncInvoke(filename, handler);

            // Alternative, but std::async uses a random thread from a thread pool
            //std::async(std::launch::async, &Proactor::readFile, this, filename, handler);
        }

    private:
        // Function to read a file (simulating an I/O operation)
        void readFile(const std::string& filename, std::shared_ptr<CompletionHandler> handler) {
            std::ifstream file(filename);
            if (file.is_open()) {
                std::string content((std::istreambuf_iterator<char>(file)),
                    std::istreambuf_iterator<char>());
                file.close();

                // Once the operation is complete, call the completion handler
                handler->handleCompletion(content);
            }
            else {
                handler->handleCompletion("Error reading file: " + filename);
            }
        }

        // Private thread
        Thread m_fileThread;
    };

    // Concrete handler class that processes the completion of the operation
    class FileReadHandler : public CompletionHandler {
    public:
        void handleCompletion(const std::string& result) override {
            // Process the result of the asynchronous operation (e.g., print content).
            // Callback invoked from the m_fileThread context (the worker thread);
            // ReplyToCaller.cpp shows delivering the completion on the caller's thread.
            std::cout << "File read completed with result: \n" << result << std::endl;
            m_done.set_value();
        }

        std::future<void> Done() { return m_done.get_future(); }

    private:
        std::promise<void> m_done;
    };

    void ProactorExample() {
        // A file to read
        const auto path = std::filesystem::temp_directory_path() / "dmq_proactor_example.txt";
        std::ofstream(path) << "Hello from the proactor example";

        // Create a Proactor instance
        Proactor proactor;

        // Create a handler that will process the file read result
        auto handler = xmake_shared<FileReadHandler>();
        auto done = handler->Done();

        // Initiate an asynchronous file read operation
        proactor.asyncReadFile(path.string(), handler);

        // The main thread is free while the read runs on m_fileThread
        std::cout << "Main thread doing other work..." << std::endl;

        // Wait (bounded) for the completion, then clean up
        if (done.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
            std::cout << "Error: file read did not complete within 5 seconds" << std::endl;
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
}
