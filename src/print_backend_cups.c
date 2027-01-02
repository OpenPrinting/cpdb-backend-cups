#include <stdio.h>
#include <stdlib.h>
#include <locale.h>
#include <glib.h>
#include <string.h>
#include <gio/gunixfdlist.h>

#include <cups/cups.h>

#include "cups-notifier.h"

#include <cpdb/backend.h>
#include "backend_helper.h"

#define _CUPS_NO_DEPRECATED 1
#define BUS_NAME "org.openprinting.Backend.CUPS"

static void
on_name_acquired(GDBusConnection *connection,
                 const gchar *name,
                 gpointer not_used);
static void acquire_session_bus_name(char *bus_name);
gpointer list_printers(gpointer _dialog_name);
cpdb_dest_cb_ret_t send_printer_added(void *_dialog_name, unsigned flags, cups_dest_t *dest);
void connect_to_signals();

BackendObj *b;
GMainLoop *loop;

void update_printer_lists()
{
    g_mutex_lock(&b->dialogs_mutex);
    GHashTableIter iter;
    gpointer key, value;
    GList *dialog_names = NULL;

    g_hash_table_iter_init(&iter, b->dialogs);
    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        dialog_names = g_list_prepend(dialog_names, g_strdup(key));
    }
    
    GList *l;
    for (l = dialog_names; l != NULL; l = l->next)
    {
        const char *dialog_name = l->data;
        g_mutex_unlock(&b->dialogs_mutex);
        refresh_printer_list(b, dialog_name);
        g_mutex_lock(&b->dialogs_mutex);
    }
    g_list_free_full(dialog_names, g_free);
    g_mutex_unlock(&b->dialogs_mutex);
}

static void
on_printer_state_changed (CupsNotifier *object,
                          const gchar *text,
                          const gchar *printer_uri,
                          const gchar *printer,
                          guint printer_state,
                          const gchar *printer_state_reasons,
                          gboolean printer_is_accepting_jobs,
                          gpointer user_data)
{
    logdebug("Printer state change on printer %s: %s\n", printer, text);
    
    g_mutex_lock(&b->dialogs_mutex);
    GHashTableIter iter;
    gpointer key, value;
    GList *dialog_names = NULL;

    g_hash_table_iter_init(&iter, b->dialogs);
    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        dialog_names = g_list_prepend(dialog_names, g_strdup(key));
    }
    
    GList *l;
    for (l = dialog_names; l != NULL; l = l->next)
    {
        const char *dialog_name = l->data;
        PrinterCUPS *p = get_printer_by_name(b, dialog_name, printer);
        if(p == NULL)
            continue;
        g_mutex_unlock(&b->dialogs_mutex);
        const char *state = get_printer_state(p);
        g_mutex_lock(&b->dialogs_mutex);
        send_printer_state_changed_signal(b, dialog_name, printer,
                                            state, printer_is_accepting_jobs);
    }
    g_list_free_full(dialog_names, g_free);
    g_mutex_unlock(&b->dialogs_mutex);
}

static void
on_printer_added (CupsNotifier *object,
                  const gchar *text,
                  const gchar *printer_uri,
                  const gchar *printer,
                  guint printer_state,
                  const gchar *printer_state_reasons,
                  gboolean printer_is_accepting_jobs,
                  gpointer user_data)
{
    logdebug("Printer added: %s\n", text);
    update_printer_lists();
}

static void
on_printer_deleted (CupsNotifier *object,
                    const gchar *text,
                    const gchar *printer_uri,
                    const gchar *printer,
                    guint printer_state,
                    const gchar *printer_state_reasons,
                    gboolean printer_is_accepting_jobs,
                    gpointer user_data)
{
    logdebug("Printer deleted: %s\n", text);
    update_printer_lists();
}

int main()
{
    /*
     * Use the locale of the environment for the messages of the CUPS
     * library, so that the human-readable strings of a PPD (which are
     * localized by the CUPS library itself) are shown in the language of
     * the user the backend runs for.
     */
    setlocale(LC_MESSAGES, "");

    /* Initialize internal default settings of the CUPS library */
    (void)ippPort();

    b = get_new_BackendObj();
    if (b == NULL)
    {
        logerror("Error creating the CUPS backend object.\n");
        return 1;
    }
    cpdbInit();
    acquire_session_bus_name(BUS_NAME);

    int subscription_id = create_subscription();

    g_timeout_add_seconds (NOTIFY_LEASE_DURATION - 60,
                            renew_subscription_timeout,
                            &subscription_id);

    GError *error = NULL;
    CupsNotifier *cups_notifier = cups_notifier_proxy_new_for_bus_sync(G_BUS_TYPE_SYSTEM,
                                                                       0,
                                                                       NULL,
                                                                       CUPS_DBUS_PATH,
                                                                       NULL,
                                                                       &error);
    if (error)
    {
        logwarn("Error creating cups notify handler: %s", error->message);
        g_error_free(error);
        cups_notifier = NULL;
    }

    if (cups_notifier != NULL)
    {
        g_signal_connect(cups_notifier, "printer-state-changed",
                            G_CALLBACK(on_printer_state_changed), NULL);
        g_signal_connect(cups_notifier, "printer-deleted",
                            G_CALLBACK(on_printer_deleted), NULL);
        g_signal_connect(cups_notifier, "printer-added",
                            G_CALLBACK(on_printer_added), NULL);
    }

    loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);

    /* Main loop exited */
    logdebug("Main loop exited");
    g_main_loop_unref(loop);
    loop = NULL;

    cancel_subscription(subscription_id);
    if (cups_notifier)
        g_object_unref(cups_notifier);
}

static void acquire_session_bus_name(char *bus_name)
{
    g_bus_own_name(G_BUS_TYPE_SESSION,
                   bus_name,
                   0,                //flags
                   NULL,             //bus_acquired_handler
                   on_name_acquired, //name acquired handler
                   NULL,             //name_lost handler
                   NULL,             //user_data
                   NULL);            //user_data free function
}

static void stop_listing_dialog(const char *dialog_name)
{
    Dialog *d = find_dialog(b, dialog_name);
    if (d && d->keep_alive)
        return;

    set_dialog_cancel(b, dialog_name);
    remove_frontend(b, dialog_name);
    if (no_frontends(b))
    {
        /* Wait for any in-flight print threads before quitting */
        g_mutex_unlock(&b->dialogs_mutex);
        backend_obj_wait_for_print_threads(b);
        g_mutex_lock(&b->dialogs_mutex);
        if (no_frontends(b))
        {
            logdebug("No frontends connected and no print threads active — exiting.\n");
            g_idle_add_once((GSourceOnceFunc)g_main_loop_quit, loop);
        }
    }
}

static void
on_name_owner_changed(GDBusConnection *connection,
                      const gchar *sender_name,
                      const gchar *object_path,
                      const gchar *interface_name,
                      const gchar *signal_name,
                      GVariant *parameters,
                      gpointer user_data)
{
    const gchar *name = NULL;
    const gchar *old_owner = NULL;
    const gchar *new_owner = NULL;

    g_variant_get(parameters, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (new_owner[0] != '\0')
        return;

    g_mutex_lock(&b->dialogs_mutex);
    if (find_dialog(b, name) != NULL)
    {
        logdebug("Client %s disconnected without calling doListing(false)\n", name);
        stop_listing_dialog(name);
    }
    g_mutex_unlock(&b->dialogs_mutex);
}

static void
on_name_acquired(GDBusConnection *connection,
                 const gchar *name,
                 gpointer not_used)
{
    b->dbus_connection = connection;
    b->skeleton = print_backend_skeleton_new();
    connect_to_signals();
    connect_to_dbus(b, CPDB_BACKEND_OBJ_PATH);
    g_dbus_connection_signal_subscribe(connection,
                                       "org.freedesktop.DBus",
                                       "org.freedesktop.DBus",
                                       "NameOwnerChanged",
                                       "/org/freedesktop/DBus",
                                       NULL,
                                       G_DBUS_SIGNAL_FLAGS_NONE,
                                       on_name_owner_changed,
                                       NULL,
                                       NULL);
}

static gboolean on_handle_get_all_printers(PrintBackend *interface,
                                           GDBusMethodInvocation *invocation,
                                           gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    int num_printers;
    GHashTableIter iter;
    gpointer key, value;
    GVariantBuilder builder;
    GVariant *printer, *printers;

    cups_dest_t *dest;
    gboolean accepting_jobs;
    const char *state;
    char *name, *info, *location, *make;

    g_mutex_unlock(&b->dialogs_mutex);
    GHashTable *table = cups_get_all_printers();
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation);

    add_frontend(b, dialog_name);
    num_printers = g_hash_table_size(table);
    if (num_printers == 0)
    {
        printers = g_variant_new_array(G_VARIANT_TYPE ("(v)"), NULL, 0);
        print_backend_complete_get_all_printers(interface, invocation, 0, printers);
        goto unlock;
    }

    g_hash_table_iter_init(&iter, table);
    g_variant_builder_init(&builder, G_VARIANT_TYPE_ARRAY);
    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        name = key;
        dest = value;
        logdebug("Found printer : %s\n", name);
        info = cups_retrieve_string(dest, "printer-info");
        location = cups_retrieve_string(dest, "printer-location");
        make = cups_retrieve_string(dest, "printer-make-and-model");
        accepting_jobs = cups_is_accepting_jobs(dest);
        state = cups_printer_state(dest);
        add_printer_to_dialog(b, dialog_name, dest);
        char *printer_name = get_printer_name_for_cups_dest(dest);
        printer = g_variant_new(CPDB_PRINTER_ARGS, printer_name, printer_name, info,
                                location, make, accepting_jobs, state, BACKEND_NAME);
        g_variant_builder_add(&builder, "(v)", printer);
        g_free(printer_name);
        free(key);
        cupsFreeDests(1, value);
        free(info);
        free(location);
        free(make);
    }
    g_hash_table_destroy(table);
    printers = g_variant_builder_end(&builder);

    print_backend_complete_get_all_printers(interface, invocation, num_printers, printers);
unlock:
    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}

static gboolean on_handle_get_filtered_printer_list(PrintBackend *interface,
                                           GDBusMethodInvocation *invocation,
                                           gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    int num_printers;
    GHashTableIter iter;
    gpointer key, value;
    GVariantBuilder builder;
    GVariant *printer, *printers;

    cups_dest_t *dest;
    gboolean accepting_jobs;
    const char *state;
    char *name, *info, *location, *make;

    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation);
    gboolean hide_temp = get_hide_temp(b, dialog_name);
    gboolean hide_remote = get_hide_remote(b, dialog_name);
    g_mutex_unlock(&b->dialogs_mutex);

    GHashTable *table = cups_get_printers(hide_temp, hide_remote);

    g_mutex_lock(&b->dialogs_mutex);
    add_frontend(b, dialog_name);
    num_printers = g_hash_table_size(table);
    if (num_printers == 0)
    {
        g_hash_table_destroy(table);
        printers = g_variant_new_array(G_VARIANT_TYPE ("(v)"), NULL, 0);
        print_backend_complete_get_filtered_printer_list(interface, invocation, 0, printers);
        goto unlock;
    }

    g_hash_table_iter_init(&iter, table);
    g_variant_builder_init(&builder, G_VARIANT_TYPE_ARRAY);
    while (g_hash_table_iter_next(&iter, &key, &value))
    {
        name = key;
        dest = value;
        logdebug("Found printer : %s\n", name);
        info = cups_retrieve_string(dest, "printer-info");
        location = cups_retrieve_string(dest, "printer-location");
        make = cups_retrieve_string(dest, "printer-make-and-model");
        accepting_jobs = cups_is_accepting_jobs(dest);
        state = cups_printer_state(dest);
        add_printer_to_dialog(b, dialog_name, dest);
        char *printer_name = get_printer_name_for_cups_dest(dest);
        printer = g_variant_new(CPDB_PRINTER_ARGS, printer_name, printer_name, info,
                                location, make, accepting_jobs, state, BACKEND_NAME);
        g_variant_builder_add(&builder, "(v)", printer);
        g_free(printer_name);
        free(key);
        cupsFreeDests(1, value);
        free(info);
        free(location);
        free(make);
    }
    g_hash_table_destroy(table);
    printers = g_variant_builder_end(&builder);

    print_backend_complete_get_filtered_printer_list(interface, invocation, num_printers, printers);
unlock:
    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}

static gboolean on_handle_get_all_translations(PrintBackend *interface,
                                               GDBusMethodInvocation *invocation,
                                               const gchar *printer_name,
                                               const gchar *locale,
                                               gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    PrinterCUPS *p;
    GVariant *translations;
    const char *dialog_name;

    dialog_name = g_dbus_method_invocation_get_sender(invocation);
    p = get_printer_by_name(b, dialog_name, printer_name);
    if (p == NULL) {
        g_mutex_unlock(&b->dialogs_mutex);
        g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_FAILED, "Printer not found");
        return TRUE;
    }
    g_mutex_unlock(&b->dialogs_mutex);
    
    translations = get_printer_translations(p, locale);
    
    g_mutex_lock(&b->dialogs_mutex);
    print_backend_complete_get_all_translations(interface, invocation, translations);
    g_mutex_unlock(&b->dialogs_mutex);

    return TRUE;
}

gpointer list_printers(gpointer _dialog_name)
{
    const char *dialog_name = (const char *)_dialog_name;
    g_message("New thread for dialog at %s\n", dialog_name);
    int *cancel = get_dialog_cancel(b, dialog_name);

    cupsEnumDests(CUPS_DEST_FLAGS_NONE,
                  -1, //NO timeout
                  cancel,
                  0, //TYPE
                  0, //MASK
                  send_printer_added,
                  _dialog_name);

    g_message("Exiting thread for dialog at %s\n", dialog_name);
    return NULL;
}

cpdb_dest_cb_ret_t send_printer_added(void *_dialog_name, unsigned flags, cups_dest_t *dest)
{

    const char *dialog_name = (const char *)_dialog_name;
    char *printer_name = get_printer_name_for_cups_dest(dest);

    g_mutex_lock(&b->dialogs_mutex);
    if (dialog_contains_printer(b, dialog_name, printer_name))
    {
        g_mutex_unlock(&b->dialogs_mutex);
        g_message("%s already sent.\n", printer_name);
        g_free(printer_name);
        return 1;
    }

    add_printer_to_dialog(b, dialog_name, dest);
    g_mutex_unlock(&b->dialogs_mutex);
    
    send_printer_added_signal(b, dialog_name, dest);
    g_message("     Sent notification for printer %s\n", printer_name);

    g_free(printer_name);

    /** dest will be automatically freed later. 
     * Don't explicitly free it
     */
    return 1; //continue enumeration
}

static gboolean on_handle_do_listing(PrintBackend *interface,
                                    GDBusMethodInvocation *invocation,
                                    gboolean is_listed,
                                    gpointer not_used)
{
    g_mutex_lock(&b->dialogs_mutex);
    if(!is_listed){
        const char *dialog_name = g_dbus_method_invocation_get_sender(invocation);
        stop_listing_dialog(dialog_name);
    }
    print_backend_complete_do_listing(interface, invocation);
    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}

static gboolean on_handle_show_remote_printers(PrintBackend *interface,
                                    GDBusMethodInvocation *invocation,
                                    gboolean is_visible,
                                    gpointer not_used)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation);
    if (!is_visible){
        if (!get_hide_remote(b, dialog_name))
        {
            set_dialog_cancel(b, dialog_name);
            set_hide_remote_printers(b, dialog_name);
            g_mutex_unlock(&b->dialogs_mutex);
            refresh_printer_list(b, dialog_name);
            g_mutex_lock(&b->dialogs_mutex);
        }
    }
    else if (is_visible){
        if (get_hide_remote(b, dialog_name))
        {
            set_dialog_cancel(b, dialog_name);
            unset_hide_remote_printers(b, dialog_name);
            g_mutex_unlock(&b->dialogs_mutex);
            refresh_printer_list(b, dialog_name);
            g_mutex_lock(&b->dialogs_mutex);
        }
    }
    print_backend_complete_show_remote_printers(interface, invocation);
    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}


static gboolean on_handle_show_temporary_printers(PrintBackend *interface,
                                    GDBusMethodInvocation *invocation,
                                    gboolean is_visible,
                                    gpointer not_used)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation);
    if (!is_visible){
        if (!get_hide_temp(b, dialog_name))
        {
            set_dialog_cancel(b, dialog_name);
            set_hide_temp_printers(b, dialog_name);
            g_mutex_unlock(&b->dialogs_mutex);
            refresh_printer_list(b, dialog_name);
            g_mutex_lock(&b->dialogs_mutex);
        }
    }
    else if (is_visible){
        if (get_hide_temp(b, dialog_name))
        {
            set_dialog_cancel(b, dialog_name);
            unset_hide_temp_printers(b, dialog_name);
            g_mutex_unlock(&b->dialogs_mutex);
            refresh_printer_list(b, dialog_name);
            g_mutex_lock(&b->dialogs_mutex);
        }
    }
    print_backend_complete_show_temporary_printers(interface, invocation);
    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}

static gboolean on_handle_is_accepting_jobs(PrintBackend *interface,
                                            GDBusMethodInvocation *invocation,
                                            const gchar *printer_name,
                                            gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation);
    cups_dest_t *dest = get_dest_by_name(b, dialog_name, printer_name);
    if (dest == NULL) {
        g_mutex_unlock(&b->dialogs_mutex);
        g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_FAILED, "Printer not found");
        return TRUE;
    }
    gboolean accepting = cups_is_accepting_jobs(dest);
    print_backend_complete_is_accepting_jobs(interface, invocation, accepting);
    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}

static gboolean on_handle_get_printer_state(PrintBackend *interface,
                                            GDBusMethodInvocation *invocation,
                                            const gchar *printer_name,
                                            gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation); /// potential risk
    PrinterCUPS *p = get_printer_by_name(b, dialog_name, printer_name);
    if (p == NULL) {
        g_mutex_unlock(&b->dialogs_mutex);
        g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_FAILED, "Printer not found");
        return TRUE;
    }
    g_mutex_unlock(&b->dialogs_mutex);
    const char *state = get_printer_state(p);
    g_mutex_lock(&b->dialogs_mutex);
    logdebug("%s is %s\n", printer_name, state);
    print_backend_complete_get_printer_state(interface, invocation, state);
    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}

static gboolean on_handle_get_option_translation(PrintBackend *interface,
                                                 GDBusMethodInvocation *invocation,
                                                 const gchar *printer_name,
                                                 const gchar *option_name,
                                                 const gchar *locale,
                                                 gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation); /// potential risk
    PrinterCUPS *p = get_printer_by_name(b, dialog_name, printer_name);
    if (p == NULL) {
        g_mutex_unlock(&b->dialogs_mutex);
        g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_FAILED, "Printer not found");
        return TRUE;
    }
    g_mutex_unlock(&b->dialogs_mutex);
    char *translation = get_option_translation(p, option_name, locale);
    g_mutex_lock(&b->dialogs_mutex);
    if (translation == NULL)
        translation = g_strdup(option_name);
    print_backend_complete_get_option_translation(interface, invocation, translation);
    g_mutex_unlock(&b->dialogs_mutex);
    g_free(translation);
    return TRUE;
}

static gboolean on_handle_get_choice_translation(PrintBackend *interface,
                                                 GDBusMethodInvocation *invocation,
                                                 const gchar *printer_name,
                                                 const gchar *option_name,
                                                 const gchar *choice_name,
                                                 const gchar *locale,
                                                 gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation); /// potential risk
    PrinterCUPS *p = get_printer_by_name(b, dialog_name, printer_name);
    if (p == NULL) {
        g_mutex_unlock(&b->dialogs_mutex);
        g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_FAILED, "Printer not found");
        return TRUE;
    }
    g_mutex_unlock(&b->dialogs_mutex);
    char *translation = get_choice_translation(p, option_name,
                                                choice_name, locale);
    g_mutex_lock(&b->dialogs_mutex);
    if (translation == NULL)
        translation = g_strdup(choice_name);
    print_backend_complete_get_choice_translation(interface, invocation, translation);
    g_mutex_unlock(&b->dialogs_mutex);
    g_free(translation);
    return TRUE;
}

static gboolean on_handle_get_group_translation(PrintBackend *interface,
                                                GDBusMethodInvocation *invocation,
                                                const gchar *printer_name,
                                                const gchar *group_name,
                                                const gchar *locale,
                                                gpointer user_data)
{
    char *translation = cpdbGetGroupTranslation2(group_name, locale);
    print_backend_complete_get_group_translation(interface, invocation, translation);
    free(translation);
    return TRUE;
}

static gboolean on_handle_ping(PrintBackend *interface,
                               GDBusMethodInvocation *invocation,
                               const gchar *printer_name,
                               gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation); /// potential risk
    PrinterCUPS *p = get_printer_by_name(b, dialog_name, printer_name);
    if (p == NULL) {
        g_mutex_unlock(&b->dialogs_mutex);
        g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_FAILED, "Printer not found");
        return TRUE;
    }
    print_backend_complete_ping(interface, invocation);
    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}

static gboolean on_handle_print_socket(PrintBackend *interface,
                                     GDBusMethodInvocation *invocation,
                                     const gchar *printer_id,
                                     int num_settings,
                                     GVariant *settings,
                                     const gchar *title,
                                     gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation);
    PrinterCUPS *p = get_printer_by_name(b, dialog_name, printer_id);

    if (p == NULL) {
        g_mutex_unlock(&b->dialogs_mutex);
        g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_FAILED, "Printer not found");
        return TRUE;
    }

    // Call the renamed function
    char jobid[JOB_ID_BUFLEN];
    char socket[SOCKET_PATH_BUFLEN];
    char error_msg[256] = "";
    jobid[0] = '\0';   // prevent garbage being sent over D-Bus on failure
    socket[0] = '\0';  // used below to detect if print_socket succeeded

    g_mutex_unlock(&b->dialogs_mutex);
    print_socket(p, num_settings, settings, jobid, socket, title, error_msg, sizeof(error_msg), b);
    g_mutex_lock(&b->dialogs_mutex);

    
    /* If socket_path is empty, print_socket failed before creating the job.
    * Return a D-Bus error so the frontend doesn't hang waiting for a reply. */
    if (socket[0] == '\0') {
        logwarn("print_socket failed for printer %s\n", printer_id);
        g_mutex_unlock(&b->dialogs_mutex);
        g_dbus_method_invocation_return_error(invocation,
                                            G_IO_ERROR,
                                            G_IO_ERROR_FAILED,
                                            "%s", error_msg[0] ? error_msg : "Failed to create print job");
        return TRUE;
    }

    // Complete the D-Bus method call with the result
    print_backend_complete_print_socket(interface, invocation, jobid, socket);

    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}

static gboolean on_handle_print_fd(PrintBackend *interface,
                                   GDBusMethodInvocation *invocation,
                                   const gchar *printer_id,
                                   int num_settings,
                                   GVariant *settings,
                                   const gchar *title,
                                   gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name =
        g_dbus_method_invocation_get_sender(invocation);

    PrinterCUPS *p = get_printer_by_name(b, dialog_name, printer_id);
    if (p == NULL)
    {
        g_mutex_unlock(&b->dialogs_mutex);
        g_dbus_method_invocation_return_error(
            invocation, G_IO_ERROR, G_IO_ERROR_FAILED,
            "Printer not found: %s", printer_id);
        return TRUE;
    }

    char jobid[JOB_ID_BUFLEN];
    char error_msg[256] = "";
    int peer_fd = -1;
    jobid[0] = '\0';

    g_mutex_unlock(&b->dialogs_mutex);
    print_fd(p, num_settings, settings, jobid, &peer_fd,
             title, error_msg, sizeof(error_msg), b);
    g_mutex_lock(&b->dialogs_mutex);

    if (peer_fd == -1)
    {
        logwarn("on_handle_print_fd: failed for printer %s: %s\n",
                printer_id,
                error_msg[0] ? error_msg : "unknown error");
        g_mutex_unlock(&b->dialogs_mutex);
        g_dbus_method_invocation_return_error(
            invocation, G_IO_ERROR, G_IO_ERROR_FAILED,
            "%s", error_msg[0] ? error_msg : "Failed to create print job");
        return TRUE;
    }

    /*
     * Return peer_fd to the frontend via D-Bus UnixFD.
     */
    GUnixFDList *fd_list = g_unix_fd_list_new_from_array(&peer_fd, 1);

    g_dbus_method_invocation_return_value_with_unix_fd_list(
        invocation,
        g_variant_new("(sh)", jobid, 0),
        fd_list);

    g_object_unref(fd_list);

    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}

static gboolean on_handle_get_all_options(PrintBackend *interface,
                                          GDBusMethodInvocation *invocation,
                                          const gchar *printer_name,
                                          gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation); /// potential risk
    PrinterCUPS *p = get_printer_by_name(b, dialog_name, printer_name);
    if (p == NULL) {
        g_mutex_unlock(&b->dialogs_mutex);
        g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_FAILED, "Printer not found");
        return TRUE;
    }
    
    g_mutex_unlock(&b->dialogs_mutex);
    
    Media *medias;
    int media_count = get_all_media(p, &medias);
    GVariantBuilder *builder;
    GVariant *media_variant;
    builder = g_variant_builder_new(G_VARIANT_TYPE("a(siiia(iiii))"));
    
    for (int i = 0; i < media_count; i++)
    {
		GVariant *tuple = pack_media(&medias[i]);
		g_variant_builder_add_value(builder, tuple);
	}
	media_variant = g_variant_builder_end(builder);
    
    Option *options;
    int count = get_all_options(p, &options);
    count = add_media_to_options(p, medias, media_count, &options, count);
    GVariant *variant;
    builder = g_variant_builder_new(G_VARIANT_TYPE("a(sssia(s))"));

    for (int i = 0; i < count; i++)
    {
        GVariant *tuple = pack_option(&options[i]);
        g_variant_builder_add_value(builder, tuple);
        //g_variant_unref(tuple);
    }
    variant = g_variant_builder_end(builder);
    
    g_mutex_lock(&b->dialogs_mutex);
    print_backend_complete_get_all_options(interface, invocation, count, variant, media_count, media_variant);
    g_mutex_unlock(&b->dialogs_mutex);
    free_options(count, options);
    return TRUE;
}

static gboolean on_handle_get_all_capabilities(PrintBackend *interface,
                                               GDBusMethodInvocation *invocation,
                                               const gchar *printer_name,
                                               const gchar *locale,
                                               gpointer user_data)
{
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation);
    PrinterCUPS *p = get_printer_by_name(b, dialog_name, printer_name);
    if (p == NULL) {
        g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_FAILED, "Printer not found");
        return TRUE;
    }

    CapabilityMedia *medias;
    int media_count = get_all_capability_media(p, &medias, locale);
    GVariantBuilder *media_builder = g_variant_builder_new(G_VARIANT_TYPE("a(ssiiia(iiii))"));
    for (int i = 0; i < media_count; i++)
        g_variant_builder_add_value(media_builder, pack_capability_media(&medias[i]));
    GVariant *media_variant = g_variant_builder_end(media_builder);

    Capability *caps;
    int count = get_all_capabilities(p, &caps, locale);
    GVariantBuilder *builder = g_variant_builder_new(G_VARIANT_TYPE("a(ssssisia(ss)ii)"));
    for (int i = 0; i < count; i++)
        g_variant_builder_add_value(builder, pack_capability(&caps[i]));
    GVariant *variant = g_variant_builder_end(builder);

    print_backend_complete_get_all_capabilities(interface, invocation, count, variant,
                                                media_count, media_variant);
    free_capability_media(media_count, medias);
    free_capabilities(count, caps);
    return TRUE;
}

static gboolean on_handle_get_default_printer(PrintBackend *interface,
                                              GDBusMethodInvocation *invocation,
                                              gpointer user_data)
{
    char *def = get_default_printer(b);
    logdebug("%s\n", def);
    print_backend_complete_get_default_printer(interface, invocation, def);
    return TRUE;
}

static gboolean on_handle_keep_alive(PrintBackend *interface,
                                     GDBusMethodInvocation *invocation,
                                     gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation);
    Dialog *d = find_dialog(b, dialog_name);
    if (d) d->keep_alive = TRUE;
    print_backend_complete_keep_alive(interface, invocation);
    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}
static gboolean on_handle_replace(PrintBackend *interface,
                                  GDBusMethodInvocation *invocation,
                                  const gchar *previous_name,
                                  gpointer user_data)
{
    g_mutex_lock(&b->dialogs_mutex);
    const char *dialog_name = g_dbus_method_invocation_get_sender(invocation);
    Dialog *d = find_dialog(b, previous_name);
    if (d != NULL)
    {
        g_hash_table_steal(b->dialogs, previous_name);
        g_hash_table_insert(b->dialogs, g_strdup(dialog_name), d);
        g_message("Replaced %s --> %s\n", previous_name, dialog_name);
    }
    print_backend_complete_replace(interface, invocation);
    g_mutex_unlock(&b->dialogs_mutex);
    return TRUE;
}
void connect_to_signals()
{
    PrintBackend *skeleton = b->skeleton;
    g_signal_connect(skeleton,                               //instance
                     "handle-get-filtered-printer-list",              //signal name
                     G_CALLBACK(on_handle_get_filtered_printer_list), //callback
                     NULL);
    g_signal_connect(skeleton,                               //instance
                     "handle-get-all-printers",              //signal name
                     G_CALLBACK(on_handle_get_all_printers), //callback
                     NULL);
    g_signal_connect(skeleton,                              //instance
                     "handle-get-all-options",              //signal name
                     G_CALLBACK(on_handle_get_all_options), //callback
                     NULL);
    g_signal_connect(skeleton,                                    //instance
                     "handle-get-all-capabilities",              //signal name
                     G_CALLBACK(on_handle_get_all_capabilities), //callback
                     NULL);
    g_signal_connect(skeleton,                   //instance
                     "handle-ping",              //signal name
                     G_CALLBACK(on_handle_ping), //callback
                     NULL);
    g_signal_connect(skeleton,                                  //instance
                     "handle-get-default-printer",              //signal name
                     G_CALLBACK(on_handle_get_default_printer), //callback
                     NULL);
    g_signal_connect(skeleton,                         //instance
                     "handle-print-socket",              //signal name
                     G_CALLBACK(on_handle_print_socket), //callback
                     NULL);
    g_signal_connect(skeleton,                          //instance
                     "handle-print-fd",                 //signal name
                     G_CALLBACK(on_handle_print_fd),    //callback
                     NULL);
    g_signal_connect(skeleton,                                //instance
                     "handle-get-printer-state",              //signal name
                     G_CALLBACK(on_handle_get_printer_state), //callback
                     NULL);
    g_signal_connect(skeleton,                         //instance
                     "handle-do-listing",        //signal name
                     G_CALLBACK(on_handle_do_listing), //callback
                     NULL);
    g_signal_connect(skeleton,                         //instance
                     "handle-show-remote-printers",        //signal name
                     G_CALLBACK(on_handle_show_remote_printers), //callback
                     NULL);
    g_signal_connect(skeleton,                         //instance
                     "handle-show-temporary-printers",        //signal name
                     G_CALLBACK(on_handle_show_temporary_printers), //callback
                     NULL);
    g_signal_connect(skeleton,                                //instance
                     "handle-is-accepting-jobs",              //signal name
                     G_CALLBACK(on_handle_is_accepting_jobs), //callback
                     NULL);
    g_signal_connect(skeleton,                         //instance
                     "handle-keep-alive",              //signal name
                     G_CALLBACK(on_handle_keep_alive), //callback
                     NULL);
    g_signal_connect(skeleton,                      //instance
                     "handle-replace",              //signal name
                     G_CALLBACK(on_handle_replace), //callback
                     NULL);
    g_signal_connect(skeleton,                                      //instance
                     "handle-get-option-translation",               //signal name
                     G_CALLBACK(on_handle_get_option_translation),  //callback
                     NULL);
    g_signal_connect(skeleton,                                      //instance
                     "handle-get-choice-translation",               //signal name
                     G_CALLBACK(on_handle_get_choice_translation),  //callback
                     NULL);
    g_signal_connect(skeleton,                                      //instance
                     "handle-get-group-translation",                //signal name
                     G_CALLBACK(on_handle_get_group_translation),   //callback
                     NULL);
    g_signal_connect(skeleton,
                     "handle-get-all-translations",
                     G_CALLBACK(on_handle_get_all_translations),
                     NULL);
    
}
