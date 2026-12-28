#include "SysDataNoLock.h"

using namespace dmq;
using namespace dmq::os;
using namespace dmq::util;

static Thread workerThread2("WorkerThread2");

//----------------------------------------------------------------------------
// GetInstance
//----------------------------------------------------------------------------
SysDataNoLock& SysDataNoLock::GetInstance()
{
	static SysDataNoLock instance;
	return instance;
}

//----------------------------------------------------------------------------
// Constructor
//----------------------------------------------------------------------------
SysDataNoLock::SysDataNoLock() :
	m_systemMode(SystemMode::STARTING)
{
	SetSystemModeDelegate += MakeDelegate(this, &SysDataNoLock::SetSystemModePrivate, workerThread2);
	workerThread2.CreateThread();
}

//----------------------------------------------------------------------------
// Destructor
//----------------------------------------------------------------------------
SysDataNoLock::~SysDataNoLock()
{
	SetSystemModeDelegate -= MakeDelegate(this, &SysDataNoLock::SetSystemModePrivate, workerThread2);
	workerThread2.ExitThread();
}

//----------------------------------------------------------------------------
// SetSystemMode
//----------------------------------------------------------------------------
void SysDataNoLock::SetSystemMode(SystemMode::Type systemMode)
{
	// Invoke the private callback. SetSystemModePrivate() will be called on workerThread2.
	SetSystemModeDelegate(systemMode);
}

//----------------------------------------------------------------------------
// SetSystemModeAsyncAPI
//----------------------------------------------------------------------------
void SysDataNoLock::SetSystemModeAsyncAPI(SystemMode::Type systemMode)
{
	// Is the caller executing on workerThread2?
	if (!workerThread2.IsCurrentThread())
	{
		// Create an asynchronous delegate and reinvoke the function call on workerThread2
		MakeDelegate(this, &SysDataNoLock::SetSystemModeAsyncAPI, workerThread2).AsyncInvoke(systemMode);
		return;
	}

	// Create the callback data
	SystemModeChanged callbackData;
	callbackData.PreviousSystemMode = m_systemMode;
	callbackData.CurrentSystemMode = systemMode;

	// Update the system mode
	m_systemMode = systemMode;

	// Callback all registered subscribers
	SystemModeChangedDelegate(callbackData);
}

//----------------------------------------------------------------------------
// SetSystemModeAsyncWaitAPI
//----------------------------------------------------------------------------
SystemMode::Type SysDataNoLock::SetSystemModeAsyncWaitAPI(SystemMode::Type systemMode)
{
	// Is the caller executing on workerThread2?
	if (!workerThread2.IsCurrentThread())
	{
		// Create an asynchronous delegate and reinvoke the function call on workerThread2.
		// The IsCurrentThread() check above avoids a self-deadlock. With WAIT_INFINITE
		// a stuck worker blocks the caller forever, and if the dispatch fails (e.g. the
		// worker has exited) the call returns a default value: in production code use a
		// timeout and check delegate.IsSuccess() before trusting the result.
		auto delegate =
			MakeDelegate(this, &SysDataNoLock::SetSystemModeAsyncWaitAPI, workerThread2, dmq::WAIT_INFINITE);
		return delegate(systemMode);
	}

	// Create the callback data
	SystemModeChanged callbackData;
	callbackData.PreviousSystemMode = m_systemMode;
	callbackData.CurrentSystemMode = systemMode;

	// Update the system mode
	m_systemMode = systemMode;

	// Callback all registered subscribers
	SystemModeChangedDelegate(callbackData);

	return callbackData.PreviousSystemMode;
}

//----------------------------------------------------------------------------
// SetSystemModePrivate
//----------------------------------------------------------------------------
void SysDataNoLock::SetSystemModePrivate(SystemMode::Type systemMode)
{
	// Create the callback data
	SystemModeChanged callbackData;
	callbackData.PreviousSystemMode = m_systemMode;
	callbackData.CurrentSystemMode = systemMode;

	// Update the system mode
	m_systemMode = systemMode;

	// Callback all registered subscribers
	SystemModeChangedDelegate(callbackData);
}

