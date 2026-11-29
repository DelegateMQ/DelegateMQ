#include "SysData.h"

//----------------------------------------------------------------------------
// GetInstance
//----------------------------------------------------------------------------
SysData& SysData::GetInstance()
{
	static SysData instance;
	return instance;
}

//----------------------------------------------------------------------------
// Constructor
//----------------------------------------------------------------------------
SysData::SysData() :
	m_systemMode(SystemMode::STARTING)
{
}

//----------------------------------------------------------------------------
// Destructor
//----------------------------------------------------------------------------
SysData::~SysData()
{
}

//----------------------------------------------------------------------------
// SetSystemMode
//----------------------------------------------------------------------------
void SysData::SetSystemMode(SystemMode::Type systemMode)
{
	// Update the mode under the lock, and build the callback data from it
	SystemModeChanged callbackData;
	{
		const std::lock_guard<std::mutex> lock(m_lock);
		callbackData.PreviousSystemMode = m_systemMode;
		callbackData.CurrentSystemMode = systemMode;
		m_systemMode = systemMode;
	}

	// Call the subscribers after releasing the lock. Holding it here would
	// deadlock a subscriber that calls SetSystemMode() (synchronous ones run on
	// this thread), and block every other caller while subscribers run. The
	// cost: two threads setting the mode at once may notify in either order.
	// SysDataNoLock avoids both by making every change on one thread.
	SystemModeChangedDelegate(callbackData);
}