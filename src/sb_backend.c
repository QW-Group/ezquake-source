#include "quakedef.h"
#include "sb_backend.h"
#include <SDL3/SDL.h>

static unsigned int sb_completion_event;

qbool SB_BackendSignalCompletion(void)
{
	SDL_Event event = { 0 };

	if (!sb_completion_event)
		return true; // Registration failed, so retrying the signal cannot help.
	event.type = sb_completion_event;
	// An event already queued can deliver all results published before this call.
	return SDL_HasEvent(event.type) || SDL_PeepEvents(&event, 1, SDL_ADDEVENT, 0, 0) == 1;
}
