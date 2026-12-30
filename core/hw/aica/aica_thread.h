#pragma once
#include "types.h"

namespace aica::thread
{

void start();				// aica::init
void stop();				// aica::term
bool active();				// threaded mode running
bool onAicaThread();		// true on the AICA worker thread

bool requested();
void sh4Tick();
void resync();
bool takeSector(s16 *dst);

// RAII: exclusive, caught-up access to AICA state from the SH4 (or any non-AICA) thread.
// Nested and AICA-thread uses are no-ops.
class Sync
{
public:
	Sync();
	~Sync();
	Sync(const Sync&) = delete;
	Sync& operator=(const Sync&) = delete;
private:
	bool locked = false;
};

} // namespace aica::thread
