#include <stdint.h>

#include <weld/c.h>

int weldGoProgress(uintptr_t context, weld_progress *progress);

static int forward(void *context, const weld_progress *progress)
{
	weld_progress copy = *progress;
	return weldGoProgress((uintptr_t)context, &copy);
}

weld_progress_fn weld_go_progress(void)
{
	return forward;
}

void *weld_go_context(uintptr_t handle)
{
	return (void *)handle;
}
