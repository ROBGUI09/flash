/*
 * FreeRDP 3 dynamic virtual channel ("flash::bridge") client side.
 *
 * Loaded with:  sdl-freerdp3 ... /dvc:flash
 * The loader looks for /usr/lib/freerdp3/libflash-client.so and calls DVCPluginEntry().
 *
 * Any complete line received on the channel asks the desktop for attention
 * (xdg-activation urgency via SDL_FlashWindow) and rings a short bell.
 */

#define _GNU_SOURCE 1

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

#include <freerdp/config.h>
#include <freerdp/client/channels.h>
#include <freerdp/dvc.h>
#include <freerdp/log.h>
#include <winpr/assert.h>
#include <winpr/stream.h>

#include <SDL3/SDL.h>

extern char** environ;

#define FLASH_DVC_CHANNEL_NAME "flash::bridge"
#define TAG FREERDP_TAG("flash.client")

typedef struct
{
	GENERIC_DYNVC_PLUGIN baseDynPlugin;
} FLASH_PLUGIN;

typedef struct
{
	GENERIC_CHANNEL_CALLBACK baseCb;
	char pending[32];
	size_t pending_len;
	int discarding;
} FLASH_CALLBACK;

/* ---------------------------- host side bell ---------------------------- */

static void flash_windows_on_main_thread(void* userdata)
{
	(void)userdata;

	int count = 0;
	SDL_Window** windows = SDL_GetWindows(&count);
	if (!windows)
		return;

	for (int i = 0; i < count; i++)
	{
		SDL_Window* window = windows[i];
		if (!window)
			continue;

		const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
		if ((flags & SDL_WINDOW_HIDDEN) != 0)
			continue;

		if (!SDL_FlashWindow(window, SDL_FLASH_UNTIL_FOCUSED))
		{
			WLog_WARN(TAG, "SDL_FlashWindow failed: %s", SDL_GetError());
		}
	}

	SDL_free(windows);
}

static void flash_urgency_bell(void)
{
	if (SDL_IsMainThread())
	{
		flash_windows_on_main_thread(NULL);
		return;
	}

	/*
	 * The DVC callback runs on FreeRDP's drdynvc thread. SDL window functions
	 * must run on the SDL main thread, so queue the flash there.
	 */
	if (SDL_WasInit(SDL_INIT_EVENTS) != 0)
	{
		if (!SDL_RunOnMainThread(flash_windows_on_main_thread, NULL, false))
			WLog_WARN(TAG, "SDL_RunOnMainThread failed: %s", SDL_GetError());
	}
}

static bool sound_disabled(void)
{
	const char* value = getenv("FLASH_BELL_SOUND");
	if (!value || value[0] == '\0')
		return false;

	return strcasecmp(value, "0") == 0 || strcasecmp(value, "off") == 0 ||
	       strcasecmp(value, "false") == 0 || strcasecmp(value, "no") == 0 ||
	       strcasecmp(value, "none") == 0;
}

static int spawn_quiet_and_wait(char* const argv[], const char* file)
{
	posix_spawn_file_actions_t actions;
	if (posix_spawn_file_actions_init(&actions) != 0)
		return -1;

	(void)posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
	(void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

	pid_t pid = 0;
	const int rc = posix_spawnp(&pid, file, &actions, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&actions);
	if (rc != 0)
		return -1;

	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
	{
	}
	return 0;
}

static void* flash_sound_thread(void* userdata)
{
	(void)userdata;

	/* Freedesktop sound theme event for "window wants attention". */
	char* const canberra[] = { "canberra-gtk-play", "-i", "window-attention", NULL };
	if (spawn_quiet_and_wait(canberra, canberra[0]) == 0)
		return NULL;

	/* Fallback if canberra-gtk-play is not installed. */
	char* const paplay[] = { "paplay",
		                     "/usr/share/sounds/freedesktop/stereo/window-attention.oga",
		                     NULL };
	if (spawn_quiet_and_wait(paplay, paplay[0]) == 0)
		return NULL;

	/* Last resort: terminal bell on stderr. */
	static const char bel = '\a';
	(void)!write(STDERR_FILENO, &bel, 1);
	return NULL;
}

static void flash_bell_sound(void)
{
	if (sound_disabled())
		return;

	pthread_t thread;
	if (pthread_create(&thread, NULL, flash_sound_thread, NULL) == 0)
		pthread_detach(thread);
}

static void flash_ring(void)
{
	flash_urgency_bell();
	flash_bell_sound();
}

/* --------------------------- DVC channel glue -------------------------- */

static UINT flash_on_data_received(IWTSVirtualChannelCallback* pChannelCallback, wStream* data)
{
	FLASH_CALLBACK* callback = (FLASH_CALLBACK*)pChannelCallback;
	WINPR_ASSERT(callback);

	const BYTE* buffer = (const BYTE*)Stream_ConstPointer(data);
	const size_t length = Stream_GetRemainingLength(data);

	for (size_t i = 0; i < length; i++)
	{
		const BYTE b = buffer[i];
		if (b == '\n' || b == '\r')
		{
			if (callback->discarding)
			{
				callback->discarding = 0;
				continue;
			}
			if (callback->pending_len > 0)
			{
				callback->pending_len = 0;
				flash_ring();
			}
		}
		else if (callback->discarding)
		{
			continue;
		}
		else if (callback->pending_len + 1 < sizeof(callback->pending))
		{
			callback->pending[callback->pending_len++] = (char)b;
		}
		else
		{
			/* Overlong line: drop everything up to the next line terminator. */
			callback->pending_len = 0;
			callback->discarding = 1;
		}
	}

	return CHANNEL_RC_OK;
}

static UINT flash_on_close(IWTSVirtualChannelCallback* pChannelCallback)
{
	FLASH_CALLBACK* callback = (FLASH_CALLBACK*)pChannelCallback;
	WINPR_ASSERT(callback);
	free(callback);
	return CHANNEL_RC_OK;
}

static const IWTSVirtualChannelCallback flash_callbacks = {
	flash_on_data_received,
	NULL, /* OnOpen */
	flash_on_close,
	NULL /* pInterface */
};

static void flash_terminate(GENERIC_DYNVC_PLUGIN* plugin)
{
	(void)plugin;
}

FREERDP_ENTRY_POINT(FREERDP_API UINT VCAPITYPE DVCPluginEntry(IDRDYNVC_ENTRY_POINTS* pEntryPoints))
{
	return freerdp_generic_DVCPluginEntry(pEntryPoints, TAG, FLASH_DVC_CHANNEL_NAME,
	                                      sizeof(FLASH_PLUGIN), sizeof(FLASH_CALLBACK),
	                                      &flash_callbacks, NULL, flash_terminate);
}
