// [library:audio] WinMM timers over SDL3. timeSetEvent callbacks fire on a timer thread,
// matching the original's multimedia-timer-thread model: SDL's timer thread on desktop, and a
// thread of our own on the web (see below).

#include "miniwin.h"

#include <miniwin/mmsystem.h>

DWORD timeGetTime(void)
{
	return (DWORD) SDL_GetTicks();
}

#ifdef __EMSCRIPTEN__
// SDL_AddTimer has no timer thread on Emscripten: it is emscripten_set_timeout on the calling
// thread. There that is the game's own thread (main.cpp runs the game on the proxied main
// thread), so the music streamer's 100 ms service callback only ran when the game loop yielded
// through asyncify, re-entrantly inside its present or SDL_Delay, and not at all while the game
// was busy in a synchronous load (#28). Give each timer a real thread instead. Its waits are
// condition-variable (futex) waits, which do not unwind through asyncify.

struct MiniwinWebTimer {
	LPTIMECALLBACK callback;
	DWORD_PTR user;
	UINT id;
	UINT period;
	bool periodic;
	SDL_Mutex* mutex;
	SDL_Condition* wake;
	bool cancelled;
	MiniwinWebTimer* next;
};

static SDL_Mutex* g_webTimersLock;
static MiniwinWebTimer* g_webTimers;
static SDL_AtomicInt g_webTimerNextId;

static void DestroyWebTimer(MiniwinWebTimer* p_timer)
{
	SDL_DestroyCondition(p_timer->wake);
	SDL_DestroyMutex(p_timer->mutex);
	delete p_timer;
}

// Caller holds g_webTimersLock.
static void UnlinkWebTimer(MiniwinWebTimer* p_timer)
{
	for (MiniwinWebTimer** link = &g_webTimers; *link; link = &(*link)->next) {
		if (*link == p_timer) {
			*link = p_timer->next;
			return;
		}
	}
}

static int SDLCALL MiniwinWebTimerThread(void* p_data)
{
	MiniwinWebTimer* timer = static_cast<MiniwinWebTimer*>(p_data);

	Uint64 due = SDL_GetTicks() + timer->period;
	SDL_LockMutex(timer->mutex);
	while (!timer->cancelled) {
		Uint64 now = SDL_GetTicks();
		if (now < due) {
			SDL_WaitConditionTimeout(timer->wake, timer->mutex, (Sint32) (due - now));
			continue;
		}

		SDL_UnlockMutex(timer->mutex);
		timer->callback(timer->id, 0, timer->user, 0, 0);
		SDL_LockMutex(timer->mutex);

		if (!timer->periodic) {
			break;
		}

		// Fixed rate like WinMM, but no burst of catch-up calls after a stall.
		due += timer->period;
		now = SDL_GetTicks();
		if (due <= now) {
			due = now + timer->period;
		}
	}
	SDL_UnlockMutex(timer->mutex);

	// Unlink and free. A killed timer was already unlinked by timeKillEvent, which touches it
	// only while holding g_webTimersLock, so taking that lock here makes the free safe.
	SDL_LockMutex(g_webTimersLock);
	UnlinkWebTimer(timer);
	SDL_UnlockMutex(g_webTimersLock);
	DestroyWebTimer(timer);
	return 0;
}

MMRESULT timeSetEvent(UINT uDelay, UINT uResolution, LPTIMECALLBACK fptc, DWORD_PTR dwUser, UINT fuEvent)
{
	if (!fptc) {
		return 0;
	}

	if (!g_webTimersLock) {
		g_webTimersLock = SDL_CreateMutex();
		if (!g_webTimersLock) {
			return 0;
		}
	}

	MiniwinWebTimer* timer = new MiniwinWebTimer();
	timer->callback = fptc;
	timer->user = dwUser;
	timer->id = (UINT) SDL_AddAtomicInt(&g_webTimerNextId, 1) + 1;
	timer->period = uDelay ? uDelay : 1;
	timer->periodic = (fuEvent & TIME_PERIODIC) != 0;
	timer->mutex = SDL_CreateMutex();
	timer->wake = SDL_CreateCondition();
	timer->cancelled = false;
	if (!timer->mutex || !timer->wake) {
		DestroyWebTimer(timer);
		return 0;
	}

	SDL_LockMutex(g_webTimersLock);
	timer->next = g_webTimers;
	g_webTimers = timer;
	SDL_UnlockMutex(g_webTimersLock);

	SDL_Thread* thread = SDL_CreateThread(MiniwinWebTimerThread, "MiniwinTimer", timer);
	if (!thread) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "timeSetEvent: SDL_CreateThread failed: %s", SDL_GetError());
		SDL_LockMutex(g_webTimersLock);
		UnlinkWebTimer(timer);
		SDL_UnlockMutex(g_webTimersLock);
		DestroyWebTimer(timer);
		return 0;
	}
	SDL_DetachThread(thread);
	return (MMRESULT) timer->id;
}

MMRESULT timeKillEvent(UINT uTimerID)
{
	if (!g_webTimersLock) {
		return TIMERR_NOERROR;
	}

	MiniwinWebTimer* timer = nullptr;
	SDL_LockMutex(g_webTimersLock);
	for (MiniwinWebTimer** link = &g_webTimers; *link; link = &(*link)->next) {
		if ((*link)->id == uTimerID) {
			timer = *link;
			*link = timer->next;
			break;
		}
	}
	if (timer) {
		// Signal under the global lock so the thread cannot free the timer first. As with
		// SDL_RemoveTimer, a callback already running finishes; no new one starts.
		SDL_LockMutex(timer->mutex);
		timer->cancelled = true;
		SDL_SignalCondition(timer->wake);
		SDL_UnlockMutex(timer->mutex);
	}
	SDL_UnlockMutex(g_webTimersLock);

	return TIMERR_NOERROR;
}

#else

struct MiniwinTimer {
	LPTIMECALLBACK callback;
	DWORD_PTR user;
	UINT id;
	UINT period;
	bool periodic;
};

static Uint32 SDLCALL MiniwinTimerCallback(void* userdata, SDL_TimerID timerID, Uint32 interval)
{
	MiniwinTimer* timer = static_cast<MiniwinTimer*>(userdata);
	timer->callback(timer->id, 0, timer->user, 0, 0);

	if (timer->periodic) {
		return timer->period;
	}

	delete timer;
	return 0;
}

MMRESULT timeSetEvent(UINT uDelay, UINT uResolution, LPTIMECALLBACK fptc, DWORD_PTR dwUser, UINT fuEvent)
{
	MiniwinTimer* timer = new MiniwinTimer();
	timer->callback = fptc;
	timer->user = dwUser;
	timer->period = uDelay;
	timer->periodic = (fuEvent & TIME_PERIODIC) != 0;

	SDL_TimerID id = SDL_AddTimer(uDelay, MiniwinTimerCallback, timer);
	if (!id) {
		delete timer;
		return 0;
	}

	timer->id = (UINT) id;
	return (MMRESULT) id;
}

MMRESULT timeKillEvent(UINT uTimerID)
{
	// Note: the MiniwinTimer allocation for periodic timers is intentionally leaked on
	// kill; SDL may still be delivering a callback. The game creates exactly one
	// periodic timer for its whole lifetime.
	SDL_RemoveTimer((SDL_TimerID) uTimerID);
	return TIMERR_NOERROR;
}

#endif
