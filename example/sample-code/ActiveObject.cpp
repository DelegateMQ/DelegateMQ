/// @file
/// @brief Implement an active object pattern using delegates. 
/// An example of asynchronous method invocation. See AsyncAPI.cpp
/// for more examples.

#include "ActiveObject.h"
#include "delegate-mq/DelegateMQ.h"
#include <iostream>

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;
using namespace std;

namespace Example
{
    class ActiveObject
    {
    public:
        ActiveObject() : m_thread("ActiveObject") {
            m_thread.CreateThread();
        }

        void SetValue(double v) {
            // Is caller executing on m_thread?
            if (!m_thread.IsCurrentThread())
            {
                // Create an asynchronous delegate and reinvoke the function call on m_thread
                MakeDelegate(this, &ActiveObject::SetValue, m_thread).AsyncInvoke(v);
                return;
            }

            // m_value is always updated on m_thread
            m_value = v;
        }

        double GetValue() {
            // Is caller executing on m_thread?
            if (!m_thread.IsCurrentThread())
            {
                // Reinvoke the function call on m_thread and wait for it. The
                // std::optional is empty if the call didn't run (thread not running)
                return AsyncInvoke(this, &ActiveObject::GetValue, m_thread, WAIT_INFINITE).value_or(0.0);
            }

            // m_value is always returned on m_thread
            return m_value;
        }


        ~ActiveObject() {
            m_thread.ExitThread();
        }

    private:
        double m_value = 0.0;

        // Object has an internal thread
        Thread m_thread;
    };


    void ActiveObjectExample()
    {
        ActiveObject activeObject;
        activeObject.SetValue(1.0);
        activeObject.SetValue(2.0);
        double value = activeObject.GetValue();     // 2.0: calls run in order on m_thread
        cout << "ActiveObject value: " << value << endl;
    }
}
