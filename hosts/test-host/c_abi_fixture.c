#include <vise.h>

#include <string.h>

_Static_assert(sizeof(vise_handle_t) == 8, "handle uses fixed-width fields");
#if UINTPTR_MAX == UINT64_MAX
_Static_assert(sizeof(vise_str_view_t) == 16, "x64 string view layout");
_Static_assert(sizeof(vise_native_ctx_v1) == 304, "x64 native call context layout");
_Static_assert(sizeof(vise_target_image_info_v1) == 40, "x64 target image info layout");
_Static_assert(sizeof(vise_draw_api_v1) == 64, "x64 draw api layout");
_Static_assert(sizeof(vise_pause_command_v1) == 32, "x64 pause command layout");
_Static_assert(sizeof(vise_pause_entry_desc_v1) == 48, "x64 pause entry desc layout");
_Static_assert(sizeof(vise_hook_desc_v1) == 48, "x64 hook desc layout");
_Static_assert(sizeof(vise_host_api_v1) == 240, "x64 host table layout");
_Static_assert(offsetof(vise_host_api_v1, ctx) == 8, "x64 context offset");
_Static_assert(offsetof(vise_host_api_v1, unregister_ui) == 56, "x64 ABI 1.0 final function offset");
_Static_assert(offsetof(vise_host_api_v1, invoke_native) == 64, "x64 ABI 1.1 invoke_native offset");
_Static_assert(offsetof(vise_host_api_v1, resolve_native_name) == 80, "x64 ABI 1.1 final function offset");
_Static_assert(offsetof(vise_host_api_v1, is_menu_open) == 88, "x64 ABI 1.2 is_menu_open offset");
_Static_assert(offsetof(vise_host_api_v1, target_image) == 96, "x64 ABI 1.2 target_image offset");
_Static_assert(offsetof(vise_host_api_v1, subscribe_event) == 104, "x64 ABI 1.3 subscribe_event offset");
_Static_assert(offsetof(vise_host_api_v1, unsubscribe_event) == 112, "x64 ABI 1.3 unsubscribe_event offset");
_Static_assert(offsetof(vise_host_api_v1, emit_event) == 120, "x64 ABI 1.3 emit_event offset");
_Static_assert(offsetof(vise_host_api_v1, register_script) == 128, "x64 ABI 1.4 register_script offset");
_Static_assert(offsetof(vise_host_api_v1, unregister_script) == 136, "x64 ABI 1.4 unregister_script offset");
_Static_assert(offsetof(vise_host_api_v1, script_wait) == 144, "x64 ABI 1.4 script_wait offset");
_Static_assert(offsetof(vise_host_api_v1, register_hud) == 152, "x64 ABI 1.4 register_hud offset");
_Static_assert(offsetof(vise_host_api_v1, unregister_hud) == 160, "x64 ABI 1.4 unregister_hud offset");
_Static_assert(offsetof(vise_host_api_v1, register_key) == 168, "x64 ABI 1.4 register_key offset");
_Static_assert(offsetof(vise_host_api_v1, unregister_key) == 176, "x64 ABI 1.4 unregister_key offset");
_Static_assert(offsetof(vise_host_api_v1, register_pause_entry) == 184, "x64 ABI 1.5 register_pause_entry offset");
_Static_assert(offsetof(vise_host_api_v1, unregister_pause_entry) == 192, "x64 ABI 1.5 unregister_pause_entry offset");
_Static_assert(offsetof(vise_host_api_v1, set_pause_page_active) == 200, "x64 ABI 1.5 set_pause_page_active offset");
_Static_assert(offsetof(vise_host_api_v1, return_to_pause_entry) == 208, "x64 ABI 1.5 return_to_pause_entry offset");
_Static_assert(offsetof(vise_host_api_v1, register_hook) == 216, "x64 ABI 1.6 register_hook offset");
_Static_assert(offsetof(vise_host_api_v1, unregister_hook) == 224, "x64 ABI 1.6 unregister_hook offset");
_Static_assert(offsetof(vise_host_api_v1, read_log) == 232, "x64 ABI 1.7 read_log offset");
_Static_assert(sizeof(vise_plugin_info_v1) == 56, "x64 plugin info layout");
#endif

static struct {
    const vise_host_api_v1 *host;
    vise_handle_t tick;
} fixture;

static vise_str_view_t view(const char *text)
{
    const vise_str_view_t result = {text, strlen(text)};
    return result;
}

static void VISE_CALL tick(void *user, double dt_seconds)
{
    const int *expected = user;
    if (dt_seconds == *expected * 0.125)
        fixture.host->log(fixture.host->ctx, VISE_LOG_INFO, view("C fixture tick"));
}

VISE_PLUGIN_ENTRY(const vise_host_api_v1 *host, vise_plugin_info_v1 *info)
{
    static int expected = 3;
    int32_t present = 0;
    vise_status_t status;
    if (!vise_host_compatible(host))
        return VISE_ERR_ABI_MISMATCH;
    if (!info || !host->log || !host->query_capability || !host->register_tick ||
        !host->unregister_tick)
        return VISE_ERR_INVALID_ARG;
    if (fixture.host)
        return VISE_ERR_ALREADY_REGISTERED;
    status = host->query_capability(host->ctx, view("script_tick"), &present);
    if (status != VISE_OK || present != 1)
        return VISE_ERR_NOT_SUPPORTED;
    status = host->register_tick(host->ctx, tick, &expected, &fixture.tick);
    if (status != VISE_OK)
        return status;

    *info = (vise_plugin_info_v1){
        sizeof(*info), VISE_ABI_MAJOR, VISE_ABI_MINOR,
        view("c-abi-fixture"), view("1"), view("VISE")
    };
    fixture.host = host;
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1 *host)
{
    if (host != fixture.host)
        return;
    if (host->unregister_tick(host->ctx, fixture.tick) == VISE_OK &&
        host->unregister_tick(host->ctx, fixture.tick) == VISE_ERR_NOT_FOUND)
        host->log(host->ctx, VISE_LOG_INFO, view("C fixture shutdown"));
    fixture.host = NULL;
}
