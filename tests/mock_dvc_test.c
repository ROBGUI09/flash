/*
 * Mock DVC harness for libflash-client.so.
 *
 * Uses SDL's offscreen video driver, so no desktop windows are created.
 * Feeds fragmented event lines from a worker thread (like FreeRDP's drdynvc
 * thread) while the main thread pumps SDL events; this exercises line
 * reassembly and the SDL_RunOnMainThread flash dispatch.
 */

#include <assert.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <freerdp/config.h>
#include <freerdp/client/channels.h>
#include <freerdp/dvc.h>
#include <winpr/stream.h>

#include <SDL3/SDL.h>

static IWTSListener* g_listener;
static IWTSListenerCallback* g_listener_cb;
static IWTSPlugin* g_plugin;
static IWTSVirtualChannelCallback* g_channel_cb;
static char g_listener_name[128];

static UINT fake_create_listener(IWTSVirtualChannelManager* manager, const char* name, ULONG flags,
                                 IWTSListenerCallback* callback, IWTSListener** out)
{
	(void)manager;
	(void)flags;
	snprintf(g_listener_name, sizeof(g_listener_name), "%s", name);
	g_listener_cb = callback;
	g_listener = calloc(1, sizeof(*g_listener));
	assert(g_listener);
	*out = g_listener;
	return CHANNEL_RC_OK;
}

static UINT fake_destroy_listener(IWTSVirtualChannelManager* manager, IWTSListener* listener)
{
	(void)manager;
	free(listener);
	return CHANNEL_RC_OK;
}

static IWTSVirtualChannel g_channel;
static IWTSVirtualChannelManager g_manager = { fake_create_listener, NULL, NULL, NULL,
	                                            fake_destroy_listener };

static UINT fake_register_channel(IDRDYNVC_ENTRY_POINTS* entry, const char* name, IWTSPlugin* plugin)
{
	(void)entry;
	(void)name;
	g_plugin = plugin;
	return CHANNEL_RC_OK;
}

static IWTSPlugin* fake_get_plugin(IDRDYNVC_ENTRY_POINTS* entry, const char* name)
{
	(void)entry;
	(void)name;
	return NULL;
}

static const ADDIN_ARGV* fake_get_args(IDRDYNVC_ENTRY_POINTS* entry)
{
	(void)entry;
	return NULL;
}

static rdpSettings* fake_get_settings(IDRDYNVC_ENTRY_POINTS* entry)
{
	(void)entry;
	return NULL;
}

static rdpContext* fake_get_context(IDRDYNVC_ENTRY_POINTS* entry)
{
	(void)entry;
	return NULL;
}

static UINT send_chunk(const void* data, size_t length)
{
	BYTE buffer[64];
	assert(length <= sizeof(buffer));
	memcpy(buffer, data, length);
	wStream stream;
	Stream_StaticInit(&stream, buffer, length);
	Stream_SetPosition(&stream, 0);
	return g_channel_cb->OnDataReceived(g_channel_cb, &stream);
}

static void* sender(void* arg)
{
	(void)arg;

	/* "W\nF\r\nN\n" delivered in three arbitrary chunks -> 3 rings. */
	assert(send_chunk("W", 1) == CHANNEL_RC_OK);
	assert(send_chunk("\nF\r", 3) == CHANNEL_RC_OK);
	assert(send_chunk("\nN\n", 3) == CHANNEL_RC_OK);
	/* Empty CR/LF and overlong lines must not crash or ring. */
	assert(send_chunk("\r\n", 2) == CHANNEL_RC_OK);
	char overlong[40];
	memset(overlong, 'x', sizeof(overlong));
	overlong[sizeof(overlong) - 1] = '\n';
	assert(send_chunk(overlong, sizeof(overlong)) == CHANNEL_RC_OK);
	return NULL;
}

int main(int argc, char** argv)
{
	const char* plugin_path = argc > 1 ? argv[1] : "bin/libflash-client.so";

	assert(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS));
	SDL_Window* window = SDL_CreateWindow("mock-dvc", 64, 64, 0);
	assert(window);

	void* handle = dlopen(plugin_path, RTLD_NOW);
	if (!handle)
	{
		fprintf(stderr, "dlopen(%s) failed: %s\n", plugin_path, dlerror());
		return 1;
	}

	PDVC_PLUGIN_ENTRY entry = (PDVC_PLUGIN_ENTRY)dlsym(handle, "DVCPluginEntry");
	assert(entry);

	IDRDYNVC_ENTRY_POINTS points = { fake_register_channel, fake_get_plugin, fake_get_args,
		                             fake_get_settings,    fake_get_context };
	assert(entry(&points) == 0);
	assert(g_plugin != NULL);

	assert(g_plugin->Initialize(g_plugin, &g_manager) == 0);
	assert(strcmp(g_listener_name, "flash::bridge") == 0);
	assert(g_listener_cb != NULL);

	/* FreeRDP initializes bAccept to TRUE before invoking the listener. */
	BOOL accept = TRUE;
	assert(g_listener_cb->OnNewChannelConnection(g_listener_cb, &g_channel, NULL, &accept,
	                                             &g_channel_cb) == 0);
	assert(accept);
	assert(g_channel_cb != NULL);

	pthread_t thread;
	assert(pthread_create(&thread, NULL, sender, NULL) == 0);

	for (int i = 0; i < 500; i++)
	{
		SDL_PumpEvents();
		SDL_Delay(2);
	}

	pthread_join(thread, NULL);

	SDL_DestroyWindow(window);
	SDL_Quit();
	dlclose(handle);
	puts("mock DVC test OK");
	return 0;
}
