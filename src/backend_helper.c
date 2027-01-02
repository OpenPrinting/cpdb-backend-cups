#include "backend_helper.h"
#include <cups/cups.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <stdlib.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <cupsfilters/ipp.h>

#define MAX_ADDRESSES 10
#define _CUPS_NO_DEPRECATED 1

#if CUPS_VERSION_MAJOR < 3
static ppd_file_t *ensure_ppd(PrinterCUPS *p);
#endif

static http_t *system_conn = NULL;
static unsigned int HttpLocalTimeout = 5;

static void *print_data_thread(void *data);

/*
 * Cancel a job that was created with cupsCreateDestJob() but never handed
 * over as a finished document.  Without this, every failure path leaves an
 * orphaned job queued in cupsd.
 *
 * Use a fresh connection: on some failure paths a chunked document POST is
 * still open on this thread's CUPS_HTTP_DEFAULT, and sending Cancel-Job on
 * that same connection would corrupt the stream (and may fail to cancel).
 */
static void cancel_created_job(cups_dest_t *dest, int job_id)
{
    http_t *http = cupsConnectDest(dest, CUPS_DEST_FLAGS_NONE, 5000, NULL,
                                   NULL, 0, NULL, NULL);
    if (http == NULL) {
        logwarn("Could not connect to cancel print job %d: %s\n", job_id,
                cupsLastErrorString());
        return;
    }

    ipp_status_t status = cupsCancelDestJob(http, dest, job_id);
    httpClose(http);
    if (status != IPP_STATUS_OK)
        logwarn("Could not cancel print job %d: %s\n", job_id,
                cupsLastErrorString());
}

Mappings *map;

char *get_printer_name_for_cups_dest(const cups_dest_t *dest)
{
    if (!dest)
        return NULL;

    if (dest->instance)
        return g_strconcat(dest->name, "/", dest->instance, NULL);

    return g_strdup(dest->name);
}

/*****************BackendObj********************************/
BackendObj *get_new_BackendObj()
{
    map = get_new_Mappings();
    if (map == NULL)
        return NULL;

    BackendObj *b = (BackendObj *)(malloc(sizeof(BackendObj)));
    if (b == NULL)
        return NULL;
    b->dbus_connection = NULL;
    b->dialogs = g_hash_table_new_full(g_str_hash, g_str_equal,
                                       (GDestroyNotify)free_string,
                                       (GDestroyNotify)free_Dialog);
    g_mutex_init(&b->dialogs_mutex);
    b->num_frontends = 0;
    b->obj_path = NULL;
    b->default_printer = NULL;
    g_mutex_init(&b->print_threads_mutex);
    g_cond_init(&b->print_threads_cond);
    b->active_print_threads = 0;
    return b;
}

/** Don't free the returned value; it is owned by BackendObj */
char *get_default_printer(BackendObj *b)
{
    /**first query to see if the user default printer is set**/
    int num_dests;
    cups_dest_t *dests;
    num_dests = cupsGetDests2(CUPS_HTTP_DEFAULT, &dests);          /** Get the list of all destinations */
    cups_dest_t *dest = cupsGetDest(NULL, NULL, num_dests, dests); /** Get the default  one */
    if (dest)
    {
        /** Return the user default printer */
        char *def = get_printer_name_for_cups_dest(dest);
        cupsFreeDests(num_dests, dests);
        g_free(b->default_printer);
        b->default_printer = def;
        return def;
    }
    cupsFreeDests(num_dests, dests);

    /** Then query the system default printer **/
    ipp_t *request = ippNewRequest(IPP_OP_CUPS_GET_DEFAULT);
    ipp_t *response;
    ipp_attribute_t *attr;
    if ((response = cupsDoRequest(CUPS_HTTP_DEFAULT, request, "/")) != NULL)
    {
        if ((attr = ippFindAttribute(response, "printer-name",
                                     IPP_TAG_NAME)) != NULL)
        {
            g_free(b->default_printer);
            b->default_printer = g_strdup(ippGetString(attr, 0, NULL));
            ippDelete(response);
            return b->default_printer;
        }
    }
    ippDelete(response);
    g_free(b->default_printer);
    b->default_printer = NULL;
    return b->default_printer;
}

void connect_to_dbus(BackendObj *b, char *obj_path)
{
    b->obj_path = obj_path;
    GError *error = NULL;
    g_dbus_interface_skeleton_export(G_DBUS_INTERFACE_SKELETON(b->skeleton),
                                     b->dbus_connection,
                                     obj_path,
                                     &error);
    if (error)
    {
        logerror("Error connecting CUPS Backend to D-Bus.\n");
    }
}

void add_frontend(BackendObj *b, const char *dialog_name)
{
    Dialog *d = find_dialog(b, dialog_name);
    if (d != NULL)
    {
        /* Known frontend: start a new listing, but keep its settings */
        g_hash_table_remove_all(d->printers);
        d->cancel = 0;
        return;
    }

    d = get_new_Dialog();
    g_hash_table_insert(b->dialogs, g_strdup(dialog_name), d);
    b->num_frontends++;
}

void remove_frontend(BackendObj *b, const char *dialog_name)
{
    Dialog *d = (Dialog *)(g_hash_table_lookup(b->dialogs, dialog_name));
    if (d)
    {
        g_hash_table_remove(b->dialogs, dialog_name);
        b->num_frontends--;
    }
    g_message("Removed Frontend entry for %s", dialog_name);
}
gboolean no_frontends(BackendObj *b)
{
    if ((b->num_frontends) == 0)
        return TRUE;
    return FALSE;
}
Dialog *find_dialog(BackendObj *b, const char *dialog_name)
{
    Dialog *d = (Dialog *)(g_hash_table_lookup(b->dialogs, dialog_name));
    return d;
}
int *get_dialog_cancel(BackendObj *b, const char *dialog_name)
{
    Dialog *d = (Dialog *)(g_hash_table_lookup(b->dialogs, dialog_name));
    return (d ? &d->cancel : NULL);
}
void set_dialog_cancel(BackendObj *b, const char *dialog_name)
{
    int *x = get_dialog_cancel(b, dialog_name);
    if (x) *x = 1;
}
void reset_dialog_cancel(BackendObj *b, const char *dialog_name)
{
    int *x = get_dialog_cancel(b, dialog_name);
    if (x) *x = 0;
}
void set_hide_remote_printers(BackendObj *b, const char *dialog_name)
{
    Dialog *d = (Dialog *)(g_hash_table_lookup(b->dialogs, dialog_name));
    if (d) d->hide_remote = TRUE;
}
void unset_hide_remote_printers(BackendObj *b, const char *dialog_name)
{
    Dialog *d = (Dialog *)(g_hash_table_lookup(b->dialogs, dialog_name));
    if (d) d->hide_remote = FALSE;
}
void set_hide_temp_printers(BackendObj *b, const char *dialog_name)
{
    Dialog *d = (Dialog *)(g_hash_table_lookup(b->dialogs, dialog_name));
    if (d) d->hide_temp = TRUE;
}
void unset_hide_temp_printers(BackendObj *b, const char *dialog_name)
{
    Dialog *d = (Dialog *)(g_hash_table_lookup(b->dialogs, dialog_name));
    if (d) d->hide_temp = FALSE;
}

static cpdb_http_timeout_ret_t
http_timeout_cb(http_t *http,
		void *user_data)
{
    logdebug("HTTP timeout! (consider increasing HttpLocalTimeout/HttpRemoteTimeout value)\n");
    return (0);
}

/* Connect to the system's CUPS daemon and also tell the libcups functions to
   use the system's CUPS */
static http_t *
http_connect_system(void)
{
    const char *server = cupsServer();
    int port = ippPort();

    if (!system_conn)
    {
        if (server[0] == '/')
            logdebug("Creating http connection to CUPS daemon via domain socket: %s\n",
                        server);
        else
            logdebug("Creating http connection to CUPS daemon: %s:%d\n",
                        server, port);
        system_conn = httpConnect2(server, port, NULL, AF_UNSPEC, cupsEncryption(), 1, 3000, NULL);
    }

    if (system_conn)
    {
        httpSetTimeout(system_conn, HttpLocalTimeout, http_timeout_cb, NULL);
    }
    else
    {
        if (server[0] == '/')
            logwarn("Failed creating http connection to CUPS daemon via domain socket: %s\n",
                server);
        else
            logwarn("Failed creating http connection to CUPS daemon: %s:%d\n",
                server, port);
    }

    return (system_conn);
}

/* Close connection to system's CUPS */
static void
http_close_system(void)
{
    logdebug("Closing connection to system's CUPS daemon.\n");
    if (system_conn)
    {
        httpClose(system_conn);
        system_conn = NULL;
    }
}

/* Create a subscription for D-Bus notifications on the system's
   CUPS. This makes the CUPS daemon fire up a D-Bus notifier
   process. */
int create_subscription ()
{
    ipp_t *req;
    ipp_t *resp;
    ipp_attribute_t *attr;
    int id = 0;
    http_t *conn = NULL;

    conn = http_connect_system();
    if (conn == NULL)
    {
        logwarn("Cannot connect to local CUPS to subscribe to notifications.\n");
        return (0);
    }

    req = ippNewRequest(IPP_OP_CREATE_PRINTER_SUBSCRIPTIONS);
    ippAddString(req, IPP_TAG_OPERATION, IPP_TAG_URI,
                "printer-uri", NULL, "/");
    ippAddString(req, IPP_TAG_SUBSCRIPTION, IPP_TAG_KEYWORD,
                "notify-events", NULL, "all");
    ippAddString(req, IPP_TAG_SUBSCRIPTION, IPP_TAG_URI,
                "notify-recipient-uri", NULL, "dbus://");
    ippAddInteger(req, IPP_TAG_SUBSCRIPTION, IPP_TAG_INTEGER,
                "notify-lease-duration", NOTIFY_LEASE_DURATION);

    resp = cupsDoRequest(conn, req, "/");
    if (!resp || cupsLastError() != IPP_STATUS_OK)
    {
        logwarn("Error subscribing to CUPS notifications: %s\n",
                cupsLastErrorString ());
        ippDelete(resp);
        return (0);
    }

    attr = ippFindAttribute(resp, "notify-subscription-id", IPP_TAG_INTEGER);
    if (attr)
    {
        id = ippGetInteger(attr, 0);
    }
    else
    {
        logwarn("ipp-create-printer-subscription response doesn't contain"
                "subscription id.\n");
    }

    ippDelete(resp);
    return (id);
}

/* Renew the D-Bus notification subscription, telling to CUPS that we
   are still there and it should not let the notifier time out. */
gboolean renew_subscription (int id)
{
    ipp_t *req;
    ipp_t *resp;
    http_t *http = NULL;

    http = http_connect_system();
    if (http == NULL)
    {
        logwarn("Cannot connect to system's CUPS to renew subscriptions!\n");
        return FALSE;
    }

    req = ippNewRequest(IPP_OP_RENEW_SUBSCRIPTION);
    ippAddInteger(req, IPP_TAG_OPERATION, IPP_TAG_INTEGER,
                    "notify-subscription-id", id);
    ippAddString(req, IPP_TAG_OPERATION, IPP_TAG_URI,
                    "printer-uri", NULL, "/");
    ippAddString(req, IPP_TAG_SUBSCRIPTION, IPP_TAG_URI,
                    "notify-recipient-uri", NULL, "dbus://");
    ippAddInteger(req, IPP_TAG_SUBSCRIPTION, IPP_TAG_INTEGER,
                    "notify-lease-duration", NOTIFY_LEASE_DURATION);

    resp = cupsDoRequest(http, req, "/");
    if (!resp || cupsLastError() != IPP_STATUS_OK)
    {
        logwarn("Error renewing CUPS subscription %d: %s\n",
                id, cupsLastErrorString());
        http_close_system();
        return FALSE;
    }

    ippDelete(resp);
    http_close_system();
    return TRUE;
}

/* Function which is called as a timeout event handler to let the
   renewal of the D-Bus subscription be done to the right time. */
gboolean renew_subscription_timeout (gpointer userdata)
{
    int *subscription_id = userdata;

    logdebug("renew_subscription_timeout() in THREAD %ld\n", pthread_self());

    if (*subscription_id <= 0 || !renew_subscription(*subscription_id))
        *subscription_id = create_subscription();

    return TRUE;
}

/* Cancel the D-Bus notifier subscription, so that CUPS can terminate its
   notifier when we shut down. */
void cancel_subscription (int id)
{
    ipp_t *req;
    ipp_t *resp;
    http_t *http = NULL;

    if (id <= 0)
        return;

    http = http_connect_system();
    if (http == NULL)
    {
        logwarn("Cannot connect to system's CUPS to cancel subscriptions.\n");
        return;
    }

    req = ippNewRequest(IPP_OP_CANCEL_SUBSCRIPTION);
    ippAddString(req, IPP_TAG_OPERATION, IPP_TAG_URI,
                    "printer-uri", NULL, "/");
    ippAddInteger(req, IPP_TAG_OPERATION, IPP_TAG_INTEGER,
                    "notify-subscription-id", id);

    resp = cupsDoRequest(http, req, "/");
    if (!resp || cupsLastError() != IPP_STATUS_OK)
    {
        logwarn("Error canceling subscription to CUPS notifications: %s\n",
                cupsLastErrorString());
        http_close_system();
        return;
    }

    ippDelete(resp);
    http_close_system();
}

gboolean dialog_contains_printer(BackendObj *b, const char *dialog_name, const char *printer_name)
{
    // called with dialogs_mutex held
    Dialog *d = g_hash_table_lookup(b->dialogs, dialog_name);

    if (d == NULL || d->printers == NULL)
    {
	char *msg = malloc(sizeof(char) * (strlen(dialog_name) + 50));
        sprintf(msg, "Can't retrieve printers for dialog %s.\n", dialog_name);
        logerror(msg);
	free(msg);
        return FALSE;
    }
    if (g_hash_table_contains(d->printers, printer_name))
        return TRUE;
    return FALSE;
}

PrinterCUPS *add_printer_to_dialog(BackendObj *b, const char *dialog_name, const cups_dest_t *dest)
{
    // called with dialogs_mutex held
    char *printer_name = get_printer_name_for_cups_dest(dest);
    Dialog *d = (Dialog *)g_hash_table_lookup(b->dialogs, dialog_name);
    if (d == NULL)
    {
	char *msg = malloc(sizeof(char) * (strlen(dialog_name) + 50));
        sprintf(msg, "Invalid dialog name %s.\n", dialog_name);
        logerror(msg);
	free(msg);
        return NULL;
    }

    PrinterCUPS *p = get_new_PrinterCUPS(dest);
    if (p == NULL)
    {
        g_free(printer_name);
        return NULL;
    }
    g_hash_table_insert(d->printers, printer_name, p);
    return p;
}

void remove_printer_from_dialog(BackendObj *b, const char *dialog_name, const char *printer_name)
{
    // called with dialogs_mutex held
    Dialog *d = (Dialog *)g_hash_table_lookup(b->dialogs, dialog_name);
    if (d == NULL)
    {
	char *msg = malloc(sizeof(char) * (strlen(printer_name) + 50));
        sprintf(msg, "Unable to remove printer %s.\n", printer_name);
        logwarn(msg);
	free(msg);
        return;
    }
    g_hash_table_remove(d->printers, printer_name);
}

void send_printer_added_signal(BackendObj *b, const char *dialog_name, cups_dest_t *dest)
{

    if (dest == NULL)
    {
        logerror("Failed to send printer added signal.\n");
        return;
    }
    char *printer_name = get_printer_name_for_cups_dest(dest);
    GVariant *gv = g_variant_new(CPDB_PRINTER_ADDED_ARGS,
                                 printer_name,                                   //id
                                 printer_name,                                   //name
                                 cups_retrieve_string(dest, "printer-info"),     //info
                                 cups_retrieve_string(dest, "printer-location"), //location
                                 cups_retrieve_string(dest, "printer-make-and-model"),
                                 cups_is_accepting_jobs(dest),
                                 cups_printer_state(dest),
                                 "CUPS");

    GError *error = NULL;
    g_dbus_connection_emit_signal(b->dbus_connection,
                                  dialog_name,
                                  b->obj_path,
                                  "org.openprinting.PrintBackend",
                                  CPDB_SIGNAL_PRINTER_ADDED,
                                  gv,
                                  &error);
    g_assert_no_error(error);
}

void send_printer_removed_signal(BackendObj *b, const char *dialog_name, const char *printer_name)
{
    GError *error = NULL;
    g_dbus_connection_emit_signal(b->dbus_connection,
                                  dialog_name,
                                  b->obj_path,
                                  "org.openprinting.PrintBackend",
                                  CPDB_SIGNAL_PRINTER_REMOVED,
                                  g_variant_new("(ss)", printer_name, "CUPS"),
                                  &error);
    g_assert_no_error(error);
}

void send_printer_state_changed_signal(BackendObj *b, const char *dialog_name, const char *printer_name,
                                        const char *printer_state, gboolean printer_is_accepting_jobs)
{
    GError *error = NULL;
    g_dbus_connection_emit_signal(b->dbus_connection,
                                  dialog_name,
                                  b->obj_path,
                                  "org.openprinting.PrintBackend",
                                  CPDB_SIGNAL_PRINTER_STATE_CHANGED,
                                  g_variant_new("(ssbs)", printer_name, printer_state,
                                                printer_is_accepting_jobs, "CUPS"),
                                  &error);
    g_assert_no_error(error);
}

void notify_removed_printers(BackendObj *b, const char *dialog_name, GHashTable *new_table)
{
    // called with dialogs_mutex held
    Dialog *d = (Dialog *)g_hash_table_lookup(b->dialogs, dialog_name);
    if (!d) return;

    GHashTable *prev = d->printers;
    GList *prevlist = g_hash_table_get_keys(prev);
    logdebug("Notifying removed printers.\n");
    gpointer printer_name = NULL;
    while (prevlist)
    {
        printer_name = (char *)(prevlist->data);
        if (!g_hash_table_contains(new_table, (gchar *)printer_name))
        {
            g_message("Printer %s removed\n", (char *)printer_name);
            send_printer_removed_signal(b, dialog_name, (char *)printer_name);
            remove_printer_from_dialog(b, dialog_name, (char *)printer_name);
        }
        prevlist = prevlist->next;
    }
}

void notify_added_printers(BackendObj *b, const char *dialog_name, GHashTable *new_table)
{
    // called with dialogs_mutex held
    GHashTableIter iter;
    Dialog *d = (Dialog *)g_hash_table_lookup(b->dialogs, dialog_name);
    if (!d) return;

    GHashTable *prev = d->printers;
    logdebug("Notifying added printers.\n");
    gpointer printer_name;
    gpointer value;
    cups_dest_t *dest = NULL;
    g_hash_table_iter_init(&iter, new_table);
    while (g_hash_table_iter_next(&iter, &printer_name, &value))
    {
        if (!g_hash_table_contains(prev, (gchar *)printer_name))
        {
            g_message("Printer %s added\n", (char *)printer_name);
            dest = (cups_dest_t *)value;
            send_printer_added_signal(b, dialog_name, dest);
            add_printer_to_dialog(b, dialog_name, dest);
        }
    }
}

gboolean get_hide_remote(BackendObj *b, const char *dialog_name)
{
    Dialog *d = (Dialog *)g_hash_table_lookup(b->dialogs, dialog_name);
    return d->hide_remote;
}
gboolean get_hide_temp(BackendObj *b, const char *dialog_name)
{
    Dialog *d = (Dialog *)g_hash_table_lookup(b->dialogs, dialog_name);
    return d->hide_temp;
}
void refresh_printer_list(BackendObj *b, const char *dialog_name)
{
    g_mutex_lock(&b->dialogs_mutex);
    gboolean hide_temp = get_hide_temp(b, dialog_name);
    gboolean hide_remote = get_hide_remote(b, dialog_name);
    g_mutex_unlock(&b->dialogs_mutex);

    GHashTable *new_printers;
    new_printers = cups_get_printers(hide_temp, hide_remote);

    g_mutex_lock(&b->dialogs_mutex);
    notify_removed_printers(b, dialog_name, new_printers);
    notify_added_printers(b, dialog_name, new_printers);
    g_mutex_unlock(&b->dialogs_mutex);
}
GHashTable *get_dialog_printers(BackendObj *b, const char *dialog_name)
{
    Dialog *d = (Dialog *)g_hash_table_lookup(b->dialogs, dialog_name);
    if (d == NULL)
    {
        logerror("Invalid dialog name.\n");
        return NULL;
    }
    return d->printers;
}
PrinterCUPS *get_printer_by_name(BackendObj *b, const char *dialog_name, const char *printer_name)
{
    // called with dialogs_mutex held
    GHashTable *printers = get_dialog_printers(b, dialog_name);
    if (printers == NULL)
        return NULL;
    PrinterCUPS *p = (g_hash_table_lookup(printers, printer_name));
    if (p == NULL)
    {
        logerror("Printer '%s' does not exist for the dialog %s.\n", printer_name, dialog_name);
        return NULL;
    }
    return p;
}
cups_dest_t *get_dest_by_name(BackendObj *b, const char *dialog_name, const char *printer_name)
{
    // called with dialogs_mutex held
    GHashTable *printers = get_dialog_printers(b, dialog_name);
    if (printers == NULL)
        return NULL;
    PrinterCUPS *p = (g_hash_table_lookup(printers, printer_name));
    if (p == NULL)
    {
        logerror("Printer '%s' does not exist for the dialog %s.\n", printer_name, dialog_name);
	return NULL;
    }
    return p->dest;
}
/***************************PrinterObj********************************/
PrinterCUPS *get_new_PrinterCUPS(const cups_dest_t *dest)
{
    PrinterCUPS *p = (PrinterCUPS *)(malloc(sizeof(PrinterCUPS)));
    if (p == NULL)
    {
        logerror("Error creating PrinterCUPS");
        return NULL;
    }

    /** Make a copy of dest, because there are no guarantees 
     * whether dest will always exist or if it will be freed**/
    cups_dest_t *dest_copy = NULL;
    cupsCopyDest((cups_dest_t *)dest, 0, &dest_copy);
    if (dest_copy == NULL)
    {
        logerror("Error creating PrinterCUPS");
        free(p);
        return NULL;
    }
    p->dest = dest_copy;
    p->name = get_printer_name_for_cups_dest(dest_copy);
    p->dinfo = NULL;
    p->stream_socket_path = NULL;
#if CUPS_VERSION_MAJOR < 3
    p->ppd = NULL;
    p->ppd_tried = FALSE;
#endif

    return p;
}

void free_PrinterCUPS(PrinterCUPS *p)
{
    logdebug("Freeing printerCUPS \n");
    cupsFreeDests(1, p->dest);
    g_free(p->name);
    if (p->dinfo)
    {
        cupsFreeDestInfo(p->dinfo);
    }
#if CUPS_VERSION_MAJOR < 3
    if (p->ppd)
    {
        ppdClose(p->ppd);
        p->ppd = NULL;
    }
#endif
}

gboolean ensure_dest_info(PrinterCUPS *p)
{
    if (p->dinfo)
        return TRUE;

    /*
     * For temporary destinations (discovered but not yet set up as a local
     * queue), we need to resolve them first so that printer-uri-supported
     * is populated and cupsCopyDestInfo can query the printer capabilities.
     */
    if (cups_is_temporary(p->dest))
    {
        cups_dest_t *new_dest = cupsGetNamedDest(CUPS_HTTP_DEFAULT, p->name, NULL);
        if (new_dest == NULL)
            return FALSE;
        cupsFreeDests(1, p->dest);
        p->dest = new_dest;
    }

    p->dinfo = cupsCopyDestInfo(CUPS_HTTP_DEFAULT, p->dest);
    if (p->dinfo == NULL)
        return FALSE;

    return TRUE;
}

int get_supported(PrinterCUPS *p, char ***supported_values, const char *option_name)
{
    char **values;
    if (!ensure_dest_info(p)) {
        logwarn("Could not get destination info for %s\n", p->name);
        *supported_values = NULL;
        return 0;
    }
    ipp_attribute_t *attrs =
        cupsFindDestSupported(CUPS_HTTP_DEFAULT, p->dest, p->dinfo, option_name);
    int i, count = ippGetCount(attrs);
    if (!count)
    {
        *supported_values = NULL;
        return 0;
    }

    values = malloc(sizeof(char *) * count);
    if (values == NULL)
    {
        *supported_values = NULL;
        return 0;
    }

    for (i = 0; i < count; i++)
    {
        values[i] = extract_ipp_attribute(attrs, i, option_name);
    }
    *supported_values = values;
    return count;
}

char *get_orientation_default(PrinterCUPS *p)
{
    const char *def_value = cupsGetOption(CUPS_ORIENTATION, p->dest->num_options, p->dest->options);
    if (def_value)
    {
        switch (def_value[0])
        {
        case '0':
            return g_strdup("automatic-rotation");
        default:
            return g_strdup(ippEnumString(CUPS_ORIENTATION, atoi(def_value)));
        }
    }
    ensure_dest_info(p);
    ipp_attribute_t *attr = NULL;

    attr = cupsFindDestDefault(CUPS_HTTP_DEFAULT, p->dest, p->dinfo, CUPS_ORIENTATION);
    if (!attr)
        return g_strdup("NA");

    const char *str = ippEnumString(CUPS_ORIENTATION, ippGetInteger(attr, 0));
    if (strcmp("0", str) == 0)
        str = "automatic-rotation";
    return g_strdup(str);
}

int get_job_creation_attributes(PrinterCUPS *p, char ***values)
{
    return get_supported(p, values, "job-creation-attributes");
}

char *get_default(PrinterCUPS *p, char *option_name)
{
    /** first take care of special cases**/
    if (strcmp(option_name, CUPS_ORIENTATION) == 0)
        return get_orientation_default(p);

    /** Generic cases next **/
    ensure_dest_info(p);
    ipp_attribute_t *def_attr = cupsFindDestDefault(CUPS_HTTP_DEFAULT, p->dest, p->dinfo, option_name);
    const char *def_value = cupsGetOption(option_name, p->dest->num_options, p->dest->options);

    /** First check the option is already there in p->dest->options **/
    if (def_value)
    {
        if (def_attr && (ippGetValueTag(def_attr) == IPP_TAG_ENUM))
            return g_strdup(ippEnumString(option_name, atoi(def_value)));

        return g_strdup(def_value);
    }
    if (def_attr)
    {
        return extract_ipp_attribute(def_attr, 0, option_name);
    }

#if CUPS_VERSION_MAJOR < 3
    /* Driver-based queues: vendor PPD keywords are not known to CUPS'
     * IPP layer, their defaults come from the (cached, localized) PPD. */
    {
        ppd_file_t *ppd = ensure_ppd(p);
        ppd_option_t *po = ppd ? ppdFindOption(ppd, option_name) : NULL;
        if (po && po->defchoice[0])
            return g_strdup(po->defchoice);
    }
#endif

    return g_strdup("NA");
}
/**************Option************************************/
Option *get_NA_option()
{
    Option *o = (Option *)malloc(sizeof(Option));
    if (o == NULL)
        return NULL;
    o->option_name = "NA";
    o->default_value = "NA";
    o->num_supported = 0;
    o->supported_values = cpdbNewCStringArray(1);
    o->supported_values[0] = "bub";

    return o;
}
void print_option(const Option *opt)
{
    g_message("%s", opt->option_name);
    int i;
    for (i = 0; i < opt->num_supported; i++)
    {
        logdebug(" %s\n", opt->supported_values[i]);
    }
    logdebug("****DEFAULT: %s\n", opt->default_value);
}
void free_options(int count, Option *opts)
{
    int i, j; /**Looping variables */
    for (i = 0; i < count; i++)
    {
        free(opts[i].option_name);
        for (j = 0; j < opts[i].num_supported; j++)
        {
            free(opts[i].supported_values[j]);
        }
        free(opts[i].supported_values);
        free(opts[i].default_value);
    }
    free(opts);
}
void unpack_option_array(GVariant *var, int num_options, Option **options)
{
    Option *opt = (Option *)(malloc(sizeof(Option) * num_options));
    if (opt == NULL)
    {
        *options = NULL;
        return;
    }
    int i, j;
    char *str;
    GVariantIter *iter;
    GVariantIter *array_iter;
    char *name, *default_val;
    int num_sup;
    g_variant_get(var, "a(ssia(s))", &iter);
    for (i = 0; i < num_options; i++)
    {
        //logdebug("i = %d\n", i);

        g_variant_iter_loop(iter, "(ssia(s))", &name, &default_val,
                            &num_sup, &array_iter);
        opt[i].option_name = g_strdup(name);
        opt[i].default_value = g_strdup(default_val);
        opt[i].num_supported = num_sup;
        opt[i].supported_values = cpdbNewCStringArray(num_sup);
        for (j = 0; j < num_sup; j++)
        {
            g_variant_iter_loop(array_iter, "(s)", &str);
            opt[i].supported_values[j] = g_strdup(str); //mem
        }
        print_option(&opt[i]);
    }

    *options = opt;
}
GVariant *pack_option(const Option *opt)
{
    char *group_name = cpdbGetGroup(opt->option_name);
    GVariant **t = g_new(GVariant *, 5);
    t[0] = g_variant_new_string(opt->option_name);
    t[1] = g_variant_new_string(group_name);
    t[2] = g_variant_new_string(opt->default_value);
    t[3] = g_variant_new_int32(opt->num_supported);
    t[4] = cpdbPackStringArray(opt->num_supported, opt->supported_values);
    GVariant *tuple_variant = g_variant_new_tuple(t, 5);
    g_free(t);
    free(group_name);
    return tuple_variant;
}
GVariant *pack_media(const Media *media)
{
	GVariant **t = g_new(GVariant *, 5);
	t[0] = g_variant_new_string(media->name);
	t[1] = g_variant_new_int32(media->width);
	t[2] = g_variant_new_int32(media->length);
	t[3] = g_variant_new_int32(media->num_margins);
	t[4] = cpdbPackMediaArray(media->num_margins, media->margins);
	GVariant *tuple_variant = g_variant_new_tuple(t, 5);
	g_free(t);
	return tuple_variant;
}

GVariant *pack_capability_media(const CapabilityMedia *media)
{
    GVariant **t = g_new(GVariant *, 6);
    t[0] = g_variant_new_string(media->name);
    t[1] = g_variant_new_string(media->human_readable_name);
    t[2] = g_variant_new_int32(media->width);
    t[3] = g_variant_new_int32(media->length);
    t[4] = g_variant_new_int32(media->num_margins);
    t[5] = cpdbPackMediaArray(media->num_margins, media->margins);
    GVariant *tuple_variant = g_variant_new_tuple(t, 6);
    g_free(t);
    return tuple_variant;
}

void free_capability_media(int count, CapabilityMedia *medias)
{
    for (int i = 0; i < count; i++)
    {
        free(medias[i].name);
        free(medias[i].human_readable_name);
        free(medias[i].margins);
    }
    free(medias);
}

void free_capabilities(int count, Capability *caps)
{
    for (int i = 0; i < count; i++)
    {
        free(caps[i].option_name);
        free(caps[i].human_readable_name);
        free(caps[i].group_name);
        free(caps[i].human_readable_group);
        for (int j = 0; j < caps[i].num_supported; j++)
        {
            free(caps[i].supported_values[j]);
            free(caps[i].human_readable_choices[j]);
        }
        free(caps[i].supported_values);
        free(caps[i].human_readable_choices);
        free(caps[i].default_value);
    }
    free(caps);
}

GVariant *pack_capability(const Capability *cap)
{
    GVariant **t = g_new(GVariant *, 10);
    t[0] = g_variant_new_string(cap->option_name);
    t[1] = g_variant_new_string(cap->human_readable_name);
    t[2] = g_variant_new_string(cap->group_name);
    t[3] = g_variant_new_string(cap->human_readable_group);
    t[4] = g_variant_new_int32((gint32)cap->type);
    t[5] = g_variant_new_string(cap->default_value);
    t[6] = g_variant_new_int32(cap->num_supported);
    GVariantBuilder *b = g_variant_builder_new(G_VARIANT_TYPE("a(ss)"));
    for (int i = 0; i < cap->num_supported; i++)
        g_variant_builder_add(b, "(ss)", cap->supported_values[i],
                              cap->human_readable_choices[i]);
    if (cap->num_supported == 0)
        g_variant_builder_add(b, "(ss)", "NA", "NA");
    t[7] = g_variant_builder_end(b);
    t[8] = g_variant_new_int32(cap->range_lower);
    t[9] = g_variant_new_int32(cap->range_upper);
    GVariant *tuple_variant = g_variant_new_tuple(t, 10);
    g_free(t);
    return tuple_variant;
}

#if CUPS_VERSION_MAJOR < 3
/*
 * Transitional PPD fallback for driver-based (non-IPP) queues.
 *
 * CUPS 3.x is driverless: legacy PPD handling belongs in Printer
 * Applications (PAPPL / pappl-retrofit), not in new unguarded PPD code.
 * This block is therefore compiled out on CUPS >= 3.
 *
 * CUPS 2.x never reports the vendor PPD keywords of a driver-based queue
 * (ColorModel, InputSlot, ...) as IPP attributes, so a client that only
 * uses destination info cannot see them. We ask CUPS itself to fetch the
 * queue's PPD over IPP (cupsGetPPD2 -- CUPS-Get-PPD) instead of looking
 * for the file on disk: with sandboxed packaging (Flatpak, Snap, OCI
 * containers, immutable distros) the backend and CUPS can live in
 * different sandboxes and only IPP communication crosses them. The
 * downloaded temporary file is parsed and localized by libcups itself
 * (ppdOpenFile + ppdLocalize), which resolves both the original Adobe
 * "keyword/Human Text" strings and CUPS' multi-language PPD extension
 * into the language of the daemon -- nothing is hand-parsed here.
 */

/*
 * Fetch, parse and localize the queue's PPD once per printer and cache
 * it in the PrinterCUPS struct. Returns NULL when the queue has no PPD
 * (e.g. driverless queues) or CUPS cannot serve/parse one.
 *
 * A queue without a PPD is remembered as well, so that the PPD is
 * looked up once per printer and not once per option.
 */
static ppd_file_t *
ensure_ppd(PrinterCUPS *p)
{
    if (p->ppd)
        return p->ppd;

    if (p->ppd_tried)
        return NULL;

    p->ppd_tried = TRUE;

    /*
     * The name of a destination is "queue/instance" when it points to an
     * instance of a queue, but the PPD of a queue is named after the
     * queue itself.
     */
    char *queue = g_strdup(p->name);
    char *slash = strchr(queue, '/');
    if (slash)
        *slash = '\0';

    /* CUPS downloads the PPD over IPP into a temporary file. */
    const char *path = cupsGetPPD2(CUPS_HTTP_DEFAULT, queue);
    g_free(queue);

    if (!path)
    {
        logdebug("No PPD available for printer %s (driverless queue?)\n",
                 p->name);
        return NULL;
    }

    ppd_file_t *ppd = ppdOpenFile(path);
    unlink(path);
    if (!ppd)
    {
        logwarn("Could not parse PPD for printer %s: %s\n",
                p->name, ppdErrorString(ppdLastError(NULL)));
        return NULL;
    }

    /* Resolve the human-readable strings for the language of the daemon. */
    ppdLocalize(ppd);
    p->ppd = ppd;
    return ppd;
}
/*
 * TRUE when the option belongs to the "InstallableOptions" group of the
 * PPD. Those options configure the queue itself, they are not job
 * options, so they are not offered to the user.
 */
static gboolean
ppd_option_is_installable(ppd_file_t *ppd,
                          ppd_option_t *o)
{
    for (int g = 0; g < ppd->num_groups; g++)
    {
        if (strcmp(ppd->groups[g].name, "InstallableOptions") != 0)
            continue;

        for (int i = 0; i < ppd->groups[g].num_options; i++)
            if (&ppd->groups[g].options[i] == o)
                return TRUE;
    }

    return FALSE;
}

/*
 * TRUE when the PPD option is to be offered to the frontend.
 *
 * ppdFirstOption()/ppdNextOption() only iterate OpenUI options, so
 * UI-less keywords (ImageableArea, Default*, cupsFilter, ...) never show
 * up here.
 */
static gboolean
ppd_option_exposable(ppd_file_t *ppd,
                     ppd_option_t *o)
{
    /* No choices at all: nothing to choose from. */
    if (o->num_choices <= 0)
        return FALSE;

    /*
     * PickMany options hold more than one value, which the single
     * valued option list of the frontend cannot express.
     */
    if (o->ui == PPD_UI_PICKMANY)
        return FALSE;

    /*
     * The paper size is owned by the media tab of the frontend, so the
     * PPD counterparts are not offered a second time.
     */
    if (strcmp(o->keyword, "PageSize") == 0 ||
        strcmp(o->keyword, "PageRegion") == 0)
        return FALSE;

    /* Queue configuration, not a job option. */
    if (ppd_option_is_installable(ppd, o))
        return FALSE;

    return TRUE;
}

/*
 * A vendor PPD option that is to be exposed to the frontend.
 */
typedef struct
{
    char  *keyword;    /* PPD keyword, used as the CPDB option name */
    char  *defchoice;  /* Default choice */
    int    num_choices;
    char **choices;    /* Computer-readable choice names */
} ppd_option_add_t;

/*
 * Collect the PPD (vendor) options of the queue. The option name keeps
 * the PPD keyword so it round-trips as a CUPS job option (lp -o
 * ColorModel=...); display strings are served from the localized
 * o->text / choice->text by the translation getters.
 *
 * The result is a copy of the PPD data: the caller may release the IPP
 * option names it passed in afterwards.
 *
 * Returns a newly allocated array (free with free_ppd_options()) and sets
 * *num to the number of entries.
 */
static ppd_option_add_t *
collect_ppd_options(PrinterCUPS *p,
                    int *num)
{
    *num = 0;

    ppd_file_t *ppd = ensure_ppd(p);
    if (!ppd)
        return NULL;

    int count = 0;
    ppd_option_t *o = ppdFirstOption(ppd);
    while (o)
    {
        if (ppd_option_exposable(ppd, o))
            count++;
        o = ppdNextOption(ppd);
    }

    if (!count)
        return NULL;

    ppd_option_add_t *list = (ppd_option_add_t *)calloc(count,
                                                        sizeof(ppd_option_add_t));
    if (!list)
        return NULL;

    int i = 0;
    o = ppdFirstOption(ppd);
    while (o)
    {
        if (ppd_option_exposable(ppd, o))
        {
            list[i].keyword       = g_strdup(o->keyword);
            list[i].defchoice     = g_strdup(o->defchoice);
            list[i].num_choices   = o->num_choices;
            list[i].choices       = cpdbNewCStringArray(o->num_choices);
            for (int j = 0; j < o->num_choices; j++)
                list[i].choices[j] = g_strdup(o->choices[j].choice);
            i++;
        }
        o = ppdNextOption(ppd);
    }

    *num = count;
    return list;
}

/*
 * Release a list of PPD options collected by collect_ppd_options().
 */
static void
free_ppd_options(ppd_option_add_t *list,
                 int num)
{
    if (!list)
        return;

    for (int i = 0; i < num; i++)
    {
        g_free(list[i].keyword);
        g_free(list[i].defchoice);
        for (int j = 0; j < list[i].num_choices; j++)
            g_free(list[i].choices[j]);
        g_free(list[i].choices);
    }

    free(list);
}

/*
 * Concepts that CUPS offers both as an IPP attribute and as a PPD
 * keyword. The IPP name is what the frontend and the job options use,
 * the PPD keyword is what CUPS still passes on to the driver.
 *
 * The order of the keywords matters: cupsd looks them up in this order,
 * so the first keyword of an IPP name that the PPD actually has wins.
 */
typedef struct
{
    const char *ipp_name;
    const char *ppd_keyword;
} ipp_ppd_option_t;

static const ipp_ppd_option_t ipp_ppd_options[] =
{
    { "media-source",       "InputSlot" },
    { "media-source",       "HPPaperSource" },
    { "media-type",         "MediaType" },
    { "output-bin",         "OutputBin" },
    { "sides",              "Duplex" },
    { "sides",              "JCLDuplex" },
    { "sides",              "EFDuplex" },
    { "sides",              "EFDuplexing" },
    { "sides",              "KD03Duplex" },
    { "printer-resolution", "Resolution" },
    { "printer-resolution", "JCLResolution" },
    { "printer-resolution", "SetResolution" },
    { "printer-resolution", "CNRes_PGP" },
    { "print-color-mode",   "ColorModel" },
    { "print-quality",      "cupsPrintQuality" }
};

/*
 * Return the index of the mapping row for a PPD keyword, or -1.
 */
static int
ppd_mapping_row_for_keyword(const char *keyword)
{
    for (size_t i = 0; i < G_N_ELEMENTS(ipp_ppd_options); i++)
        if (strcmp(ipp_ppd_options[i].ppd_keyword, keyword) == 0)
            return (int)i;

    return -1;
}

/*
 * The PPD option that CUPS uses for an IPP attribute, if the queue has
 * one. Rows of the same IPP name are kept in cupsd's lookup order, so
 * the first match is the one that cupsd itself would use.
 */
static ppd_option_t *
ppd_option_for_ipp(ppd_file_t *ppd,
                   const char *ipp_name)
{
    if (!ppd || !ipp_name)
        return NULL;

    for (size_t i = 0; i < G_N_ELEMENTS(ipp_ppd_options); i++)
    {
        if (strcmp(ipp_ppd_options[i].ipp_name, ipp_name) != 0)
            continue;

        ppd_option_t *po = ppdFindOption(ppd,
                                         ipp_ppd_options[i].ppd_keyword);
        if (po)
            return po;
    }

    return NULL;
}

/*
 * Turn a PPD keyword into the lowercase IPP keyword that cupsd uses.
 * This follows pwg_unppdize_name() from CUPS (cups/ppd-cache.c), which
 * is what generated the supported values the frontend sees.
 */
static char *
unppdize_name(const char *ppd,
              const char *dashchars)
{
    /*
     * An already lowercase name without characters that need a dash is
     * used as-is, exactly like pwg_unppdize_name() in CUPS.
     */
    if (g_ascii_islower(*ppd))
    {
        const char *p;

        for (p = ppd + 1; *p; p++)
            if (g_ascii_isupper(*p) || strchr(dashchars, *p) ||
                (*p == '-' && p[-1] == '-') ||
                (*p == '-' && p[1] == '\0'))
                break;

        if (!*p)
            return g_strdup(ppd);
    }

    char *name = g_malloc(2 * strlen(ppd) + 1);
    char *ptr = name;
    gboolean nodash = TRUE;

    for (; *ppd; ppd++)
    {
        if (g_ascii_isalnum(*ppd))
        {
            *ptr++ = g_ascii_tolower(*ppd);
            nodash = FALSE;
        }
        else if (*ppd == '-' || strchr(dashchars, *ppd))
        {
            if (!nodash)
            {
                *ptr++ = '-';
                nodash = TRUE;
            }
        }
        else
        {
            *ptr++ = *ppd;
            nodash = FALSE;
        }

        if (!nodash)
        {
            if (!g_ascii_isupper(*ppd) && g_ascii_isalnum(*ppd) &&
                g_ascii_isupper(ppd[1]))
            {
                *ptr++ = '-';
                nodash = TRUE;
            }
            else if (!g_ascii_isdigit(*ppd) && g_ascii_isdigit(ppd[1]))
            {
                *ptr++ = '-';
                nodash = TRUE;
            }
        }
    }

    while (ptr > name && ptr[-1] == '-')
        ptr--;
    *ptr = '\0';

    return name;
}

/*
 * Map a PPD InputSlot choice to the PWG media-source keyword that cupsd
 * derives from it (cups/ppd-cache.c, _ppdCacheCreateWithPPD).
 */
static char *
ipp_media_source_from_ppd(const char *choice)
{
    if (!g_ascii_strncasecmp(choice, "Auto", 4) ||
        !g_ascii_strcasecmp(choice, "Default"))
        return g_strdup("auto");
    if (!g_ascii_strcasecmp(choice, "Cassette"))
        return g_strdup("main");
    if (!g_ascii_strcasecmp(choice, "PhotoTray"))
        return g_strdup("photo");
    if (!g_ascii_strcasecmp(choice, "CDTray"))
        return g_strdup("disc");
    if (!g_ascii_strncasecmp(choice, "Multipurpose", 12) ||
        !g_ascii_strcasecmp(choice, "MP") ||
        !g_ascii_strcasecmp(choice, "MPTray"))
        return g_strdup("by-pass-tray");
    if (!g_ascii_strcasecmp(choice, "LargeCapacity"))
        return g_strdup("large-capacity");
    if (!g_ascii_strncasecmp(choice, "Lower", 5))
        return g_strdup("bottom");
    if (!g_ascii_strncasecmp(choice, "Middle", 6))
        return g_strdup("middle");
    if (!g_ascii_strncasecmp(choice, "Upper", 5))
        return g_strdup("top");
    if (!g_ascii_strncasecmp(choice, "Side", 4))
        return g_strdup("side");
    if (!g_ascii_strcasecmp(choice, "Roll"))
        return g_strdup("main-roll");

    return unppdize_name(choice, "_");
}

/*
 * Does a PPD choice match one of the standard media types of CUPS?
 */
static gboolean
ppd_choice_matches_media_type(const char *choice,
                              const char *ppd_name,
                              int match_length)
{
    if (match_length <= 0)
        return !g_ascii_strcasecmp(choice, ppd_name);

    return !g_ascii_strncasecmp(choice, ppd_name, match_length);
}

/*
 * Map a PPD MediaType choice to the PWG media-type keyword that cupsd
 * derives from it (cups/ppd-cache.c, _ppdCacheCreateWithPPD).
 */
static char *
ipp_media_type_from_ppd(ppd_option_t *po,
                        const char *choice)
{
    static const struct
    {
        const char *ppd_name;
        int match_length;
        const char *pwg_name;
    } standard_types[] =
    {
        { "Auto",        4, "auto" },
        { "Any",        -1, "auto" },
        { "Default",    -1, "auto" },
        { "Card",        4, "cardstock" },
        { "Env",         3, "envelope" },
        { "Gloss",       5, "photographic-glossy" },
        { "HighGloss",  -1, "photographic-high-gloss" },
        { "Matte",      -1, "photographic-matte" },
        { "Plain",       5, "stationery" },
        { "Coated",      6, "stationery-coated" },
        { "Inkjet",     -1, "stationery-inkjet" },
        { "Letterhead", -1, "stationery-letterhead" },
        { "Preprint",    8, "stationery-preprinted" },
        { "Recycled",   -1, "stationery-recycled" },
        { "Transparen", 10, "transparency" }
    };
    int match = -1;

    for (size_t j = 0; j < G_N_ELEMENTS(standard_types); j++)
        if (ppd_choice_matches_media_type(choice, standard_types[j].ppd_name,
                                          standard_types[j].match_length))
            match = (int)j;

    if (match < 0)
        return unppdize_name(choice, "_");

    /*
     * CUPS drops the standard name when more than one choice of the
     * option maps to it, and treats the three names that map to "auto"
     * as one group.
     */
    int matches = 0;
    for (int i = 0; i < po->num_choices; i++)
    {
        const char *c = po->choices[i].choice;

        if (match < 3)
        {
            if (ppd_choice_matches_media_type(c, standard_types[0].ppd_name,
                                              standard_types[0].match_length) ||
                ppd_choice_matches_media_type(c, standard_types[1].ppd_name,
                                              standard_types[1].match_length) ||
                ppd_choice_matches_media_type(c, standard_types[2].ppd_name,
                                              standard_types[2].match_length))
                matches++;
        }
        else if (ppd_choice_matches_media_type(c,
                                               standard_types[match].ppd_name,
                                               standard_types[match].match_length))
            matches++;
    }

    if (matches > 1)
        return unppdize_name(choice, "_");

    return g_strdup(standard_types[match].pwg_name);
}

/*
 * Map a PPD resolution choice to the IPP resolution keyword ("600dpi",
 * "600x1200dpi"). cupsd parses the same way in scheduler/printers.c.
 */
static char *
ipp_resolution_from_ppd(const char *choice)
{
    char *end;
    long x = strtol(choice, &end, 10);
    long y;

    if (end == choice || x <= 0)
        return NULL;

    if (*end == 'x')
    {
        char *end2;
        y = strtol(end + 1, &end2, 10);
        if (end2 == end + 1 || y <= 0)
            return NULL;
    }
    else
        y = x;

    char buf[64];
    if (x == y)
        g_snprintf(buf, sizeof(buf), "%lddpi", x);
    else
        g_snprintf(buf, sizeof(buf), "%ldx%lddpi", x, y);

    return g_strdup(buf);
}

/*
 * Classify a PPD ColorModel choice as monochrome or color. Drivers use
 * many names (Gray, Grayscale, RGB, CMYK, ...), so match the words.
 */
static char *
ipp_color_mode_from_ppd(const char *choice)
{
    char *lower = g_ascii_strdown(choice, -1);
    char *result = NULL;

    if (strstr(lower, "mono") || strstr(lower, "gray") ||
        strstr(lower, "grey") || strstr(lower, "black"))
        result = g_strdup("monochrome");
    else if (strstr(lower, "color") || strstr(lower, "colour") ||
             strstr(lower, "rgb") || strstr(lower, "cmyk") ||
             strstr(lower, "cmy"))
        result = g_strdup("color");

    g_free(lower);
    return result;
}

/*
 * Map a PPD cupsPrintQuality choice to the IPP enum value.
 */
static char *
ipp_quality_from_ppd(const char *choice)
{
    if (!g_ascii_strcasecmp(choice, "draft"))
        return g_strdup("3");
    if (!g_ascii_strcasecmp(choice, "normal"))
        return g_strdup("4");
    if (!g_ascii_strcasecmp(choice, "high"))
        return g_strdup("5");
    if (choice[0] && strspn(choice, "0123456789") == strlen(choice))
        return g_strdup(choice);

    return NULL;
}

/*
 * Map a PPD duplex choice to the IPP sides keyword.
 */
static char *
ipp_sides_from_ppd(const char *choice)
{
    if (!g_ascii_strcasecmp(choice, "None") ||
        !g_ascii_strcasecmp(choice, "Simplex"))
        return g_strdup("one-sided");
    if (!g_ascii_strcasecmp(choice, "DuplexNoTumble"))
        return g_strdup("two-sided-long-edge");
    if (!g_ascii_strcasecmp(choice, "DuplexTumble"))
        return g_strdup("two-sided-short-edge");

    return NULL;
}

/*
 * Map a PPD choice of a mapped option to its IPP value, or NULL when
 * the choice only exists in the PPD.
 */
static char *
ipp_value_from_ppd_choice(const char *ipp_name,
                          ppd_option_t *po,
                          const char *choice)
{
    if (strcmp(ipp_name, "media-source") == 0)
        return ipp_media_source_from_ppd(choice);
    if (strcmp(ipp_name, "media-type") == 0)
        return ipp_media_type_from_ppd(po, choice);
    if (strcmp(ipp_name, "output-bin") == 0)
        return unppdize_name(choice, "_");
    if (strcmp(ipp_name, "sides") == 0)
        return ipp_sides_from_ppd(choice);
    if (strcmp(ipp_name, "printer-resolution") == 0)
        return ipp_resolution_from_ppd(choice);
    if (strcmp(ipp_name, "print-color-mode") == 0)
        return ipp_color_mode_from_ppd(choice);
    if (strcmp(ipp_name, "print-quality") == 0)
        return ipp_quality_from_ppd(choice);

    return NULL;
}

/*
 * Find the PPD choice that corresponds to an IPP value. Values that
 * are not mapped (PPD-only choices) are matched by their literal name.
 */
static ppd_choice_t *
ppd_choice_for_ipp(const char *ipp_name,
                   ppd_option_t *po,
                   const char *ipp_value)
{
    for (int i = 0; i < po->num_choices; i++)
    {
        char *mapped = ipp_value_from_ppd_choice(ipp_name, po,
                                                 po->choices[i].choice);
        gboolean equal = mapped && !g_ascii_strcasecmp(mapped, ipp_value);
        g_free(mapped);

        if (equal)
            return &po->choices[i];
    }

    for (int i = 0; i < po->num_choices; i++)
        if (!g_ascii_strcasecmp(po->choices[i].choice, ipp_value))
            return &po->choices[i];

    return NULL;
}

/*
 * TRUE when the value is already in the list (case-insensitive).
 */
static gboolean
value_in_list(char **values,
              int count,
              const char *value)
{
    for (int i = 0; i < count; i++)
        if (values[i] && !g_ascii_strcasecmp(values[i], value))
            return TRUE;

    return FALSE;
}

/*
 * Merge a PPD option into the IPP option that represents the same
 * concept. The choice set of the PPD comes first (it is what the
 * printer actually offers), with the IPP name for every choice that
 * exists in both and the PPD name for the PPD-only choices. IPP-only
 * choices are kept as well, so that the dialog does not lose values the
 * printer accepts.
 */
static void
merge_ppd_option(Option *opt,
                 ppd_option_t *po,
                 const char *ipp_name)
{
    int capacity = po->num_choices + opt->num_supported + 1;
    char **values = g_new0(char *, capacity);
    int count = 0;

    for (int i = 0; i < po->num_choices; i++)
    {
        const char *choice = po->choices[i].choice;
        char *mapped = ipp_value_from_ppd_choice(ipp_name, po, choice);
        const char *value = mapped ? mapped : choice;

        if (!value_in_list(values, count, value))
            values[count++] = g_strdup(value);

        g_free(mapped);
    }

    for (int i = 0; i < opt->num_supported; i++)
        if (!value_in_list(values, count, opt->supported_values[i]))
            values[count++] = g_strdup(opt->supported_values[i]);

    for (int i = 0; i < opt->num_supported; i++)
        g_free(opt->supported_values[i]);
    g_free(opt->supported_values);
    opt->supported_values = values;
    opt->num_supported = count;

    /*
     * The PPD default is the default of the printer; some IPP options
     * do not even have a default attribute.
     */
    char *ppd_default = ipp_value_from_ppd_choice(ipp_name, po,
                                                  po->defchoice);
    const char *default_value = ppd_default;

    if (!default_value && value_in_list(values, count, po->defchoice))
        default_value = po->defchoice;

    if (default_value && value_in_list(values, count, default_value))
    {
        g_free(opt->default_value);
        opt->default_value = g_strdup(default_value);
    }
    else if (!opt->default_value ||
             !value_in_list(values, count, opt->default_value))
    {
        g_free(opt->default_value);
        opt->default_value = count ? g_strdup(values[0]) : g_strdup("");
    }

    g_free(ppd_default);
}

/*
 * Append the collected PPD (vendor) options to the option array.
 *
 * A PPD option that represents the same concept as an IPP option of the
 * queue is merged into that IPP option instead of being added a second
 * time. Vendor-only options are added as PPD keywords.
 *
 * Returns the updated optsIndex.
 */
static int
add_ppd_options(PrinterCUPS *p,
                Option *opts,
                int optsIndex,
                const ppd_option_add_t *ppd_opts,
                int ppd_count)
{
    ppd_file_t *ppd = ensure_ppd(p);
    int *rows = g_new(int, ppd_count > 0 ? ppd_count : 1);

    for (int i = 0; i < ppd_count; i++)
        rows[i] = ppd_mapping_row_for_keyword(ppd_opts[i].keyword);

    for (int i = 0; i < ppd_count; i++)
    {
        const char *ipp_name = NULL;
        ppd_option_t *po = NULL;

        if (rows[i] >= 0)
        {
            ipp_name = ipp_ppd_options[rows[i]].ipp_name;

            /*
             * Only the keyword that cupsd itself prefers is shown; an
             * alias such as JCLDuplex does not become a second entry.
             */
            gboolean preferred = TRUE;
            for (int k = 0; k < ppd_count; k++)
            {
                if (rows[k] < 0 || rows[k] >= rows[i])
                    continue;
                if (strcmp(ipp_ppd_options[rows[k]].ipp_name, ipp_name) == 0)
                {
                    preferred = FALSE;
                    break;
                }
            }
            if (!preferred)
                continue;

            po = ppd ? ppdFindOption(ppd, ppd_opts[i].keyword) : NULL;
        }

        Option *merged = NULL;
        if (ipp_name)
        {
            for (int k = 0; k < optsIndex; k++)
            {
                if (strcmp(opts[k].option_name, ipp_name) == 0)
                {
                    merged = &opts[k];
                    break;
                }
            }
        }

        if (merged && po)
        {
            merge_ppd_option(merged, po, ipp_name);
            continue;
        }

        opts[optsIndex].option_name = g_strdup(ppd_opts[i].keyword);
        opts[optsIndex].default_value = g_strdup(ppd_opts[i].defchoice);
        opts[optsIndex].num_supported = ppd_opts[i].num_choices;
        opts[optsIndex].supported_values =
            cpdbNewCStringArray(opts[optsIndex].num_supported);
        for (int j = 0; j < opts[optsIndex].num_supported; j++)
            opts[optsIndex].supported_values[j] =
                g_strdup(ppd_opts[i].choices[j]);

        /*
         * A PPD option without a default choice gets the first supported
         * choice, an empty default is of no use to the user.
         */
        if (opts[optsIndex].default_value[0] == '\0')
        {
            g_free(opts[optsIndex].default_value);
            opts[optsIndex].default_value =
                g_strdup(opts[optsIndex].supported_values[0]);
        }

        optsIndex++;
    }

    g_free(rows);
    return optsIndex;
}

/*
 * Add a job option for a setting of the frontend. When the option and
 * the choice exist both as an IPP attribute and as a PPD option, both
 * are sent to CUPS, so that the driver gets exactly what the user saw.
 * A PPD-only choice is sent as PPD keyword only.
 */
static int
add_ipp_and_ppd_option(PrinterCUPS *p,
                       const char *name,
                       const char *value,
                       int num_options,
                       cups_option_t **options)
{
    ppd_option_t *po = ppd_option_for_ipp(ensure_ppd(p), name);

    if (po)
    {
        ppd_choice_t *pc = ppd_choice_for_ipp(name, po, value);

        if (pc)
        {
            char *mapped = ipp_value_from_ppd_choice(name, po, pc->choice);
            gboolean in_both = mapped &&
                               !g_ascii_strcasecmp(mapped, value);
            g_free(mapped);

            if (in_both)
                num_options = cupsAddOption(name, value, num_options,
                                            options);

            return cupsAddOption(po->keyword, pc->choice, num_options,
                                 options);
        }
    }

    return cupsAddOption(name, value, num_options, options);
}
#endif /* CUPS_VERSION_MAJOR < 3 */

int get_all_options(PrinterCUPS *p, Option **options)
{
    ensure_dest_info(p);

    char **option_names;
    int num_options = get_job_creation_attributes(p, &option_names); /** number of options to be returned**/

    /** Addition options not present in "job-creation-attributes" **/
    char *additional_options[] = {"media-source", "media-type"}; 
    int sz = sizeof(additional_options) / sizeof(char *);

    /** Add additional attributes to current option_names list **/
    char **tmp_names = realloc(option_names, sizeof(char *) * (num_options+sz)); 
    if (!tmp_names) {
        for (int k = 0; k < num_options; k++) g_free(option_names[k]);
        free(option_names);
        return 0;
    }
    option_names = tmp_names;
    for (int i=0; i<sz; i++) 
        option_names[num_options+i] = g_strdup(additional_options[i]);
    num_options += sz;

    int i, j, optsIndex = 0;                                         /**Looping variables **/

#if CUPS_VERSION_MAJOR < 3
    /* Collect the vendor PPD options of the queue. */
    int ppd_count = 0;
    ppd_option_add_t *ppd_opts = collect_ppd_options(p, &ppd_count);
#else
    int ppd_count = 0;
#endif

    Option *opts = (Option *)(calloc(num_options + 20 + ppd_count, sizeof(Option))); /**Option array, which will be filled **/
    ipp_attribute_t *vals;                                                /** Variable to store the values of the options **/
    

    for (i = 0; i < num_options; i++)
    {
        // Hardcode CUPS specific option
        if(
            (strcmp(option_names[i], "booklet") == 0) ||
            (strcmp(option_names[i], "ipp-attribute-fidelity") == 0) ||
            (strcmp(option_names[i], "job-sheets") == 0) ||
            (strcmp(option_names[i], "media") == 0) ||
            (strcmp(option_names[i], "media-col") == 0) ||
            (strcmp(option_names[i], "mirror") == 0) ||
            (strcmp(option_names[i], "multiple-document-handling") == 0) ||
            (strcmp(option_names[i], "number-up") == 0) ||
            (strcmp(option_names[i], "number-up-layout") == 0) ||
            (strcmp(option_names[i], "orientation-requested") == 0) ||
            (strcmp(option_names[i], "page-border") == 0) ||
            (strcmp(option_names[i], "page-delivery") == 0) ||
            (strcmp(option_names[i], "page-set") == 0) ||
            (strcmp(option_names[i], "position") == 0) ||
            (strcmp(option_names[i], "print-scaling") == 0)
        )
        {
            g_free(option_names[i]);
            continue;
        }

        opts[optsIndex].option_name = option_names[i];
        vals = cupsFindDestSupported(CUPS_HTTP_DEFAULT, p->dest, p->dinfo, option_names[i]);
        if (vals)
            opts[optsIndex].num_supported = ippGetCount(vals);
        else
            opts[optsIndex].num_supported = 0;

        /*
         * An option without any value is of no use to the user, so it is
         * not offered at all.
         */
        if (opts[optsIndex].num_supported == 0)
        {
            g_free(opts[optsIndex].option_name);
            continue;
        }

        /** Retreive all the supported values for that option **/
        opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
        for (j = 0; j < opts[optsIndex].num_supported; j++)
        {
            opts[optsIndex].supported_values[j] = extract_ipp_attribute(vals, j, option_names[i]);
            if (opts[optsIndex].supported_values[j] == NULL)
            {
                opts[optsIndex].supported_values[j] = g_strdup("NA");
            }
        }

        /** Retrieve the default value for that option **/
        opts[optsIndex].default_value = get_default(p, option_names[i]);
        if (opts[optsIndex].default_value == NULL)
        {
            opts[optsIndex].default_value = g_strdup("NA");
        }

        optsIndex++;
    }

#if CUPS_VERSION_MAJOR < 3
    /* Expose vendor PPD options not already covered by an IPP
     * attribute or destination info (driver-based / non-IPP queues).
     * PPD options that duplicate an IPP attribute are merged into it. */
    optsIndex = add_ppd_options(p, opts, optsIndex, ppd_opts, ppd_count);
    free_ppd_options(ppd_opts, ppd_count);
#endif /* CUPS_VERSION_MAJOR < 3 */

    /* Add the booklet option */
    opts[optsIndex].option_name = g_strdup("booklet");
    opts[optsIndex].num_supported = 3;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("off");
    opts[optsIndex].supported_values[1] = g_strdup("on");
    opts[optsIndex].supported_values[2] = g_strdup("shuffle-only");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    optsIndex++;

    /* Add the ipp-attribute-fidelity option */
    opts[optsIndex].option_name = g_strdup("ipp-attribute-fidelity");
    opts[optsIndex].num_supported = 2;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("off");
    opts[optsIndex].supported_values[1] = g_strdup("on");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    optsIndex++;

    /* Add the job-sheets option */
    opts[optsIndex].option_name = g_strdup("job-sheets");
    opts[optsIndex].num_supported = 8;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("none");
    opts[optsIndex].supported_values[1] = g_strdup("classified");
    opts[optsIndex].supported_values[2] = g_strdup("confidential");
    opts[optsIndex].supported_values[3] = g_strdup("form");
    opts[optsIndex].supported_values[4] = g_strdup("secret");
    opts[optsIndex].supported_values[5] = g_strdup("standard");
    opts[optsIndex].supported_values[6] = g_strdup("topsecret");
    opts[optsIndex].supported_values[7] = g_strdup("unclassified");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup("none,none");
    }
    optsIndex++;

    /* Add the mirror option */
    opts[optsIndex].option_name = g_strdup("mirror");
    opts[optsIndex].num_supported = 2;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("off");
    opts[optsIndex].supported_values[1] = g_strdup("on");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    optsIndex++;

    /* Add the multiple-document-handling option */
    opts[optsIndex].option_name = g_strdup("multiple-document-handling");
    opts[optsIndex].num_supported = 2;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("separate-documents-uncollated-copies");
    opts[optsIndex].supported_values[1] = g_strdup("separate-documents-collated-copies");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    optsIndex++;

    /* Add the number-up option */
    opts[optsIndex].option_name = g_strdup("number-up");
    opts[optsIndex].num_supported = 6;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("1");
    opts[optsIndex].supported_values[1] = g_strdup("2");
    opts[optsIndex].supported_values[2] = g_strdup("4");
    opts[optsIndex].supported_values[3] = g_strdup("6");
    opts[optsIndex].supported_values[4] = g_strdup("9");
    opts[optsIndex].supported_values[5] = g_strdup("16");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    optsIndex++;

    /* Add the number-up-layout option */
    opts[optsIndex].option_name = g_strdup("number-up-layout");
    opts[optsIndex].num_supported = 8;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("lrtb");
    opts[optsIndex].supported_values[1] = g_strdup("lrbt");
    opts[optsIndex].supported_values[2] = g_strdup("rltb");
    opts[optsIndex].supported_values[3] = g_strdup("rlbt");
    opts[optsIndex].supported_values[4] = g_strdup("tblr");
    opts[optsIndex].supported_values[5] = g_strdup("tbrl");
    opts[optsIndex].supported_values[6] = g_strdup("btlr");
    opts[optsIndex].supported_values[7] = g_strdup("btrl");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    optsIndex++;

    /* Add the orientation-requested option */
    opts[optsIndex].option_name = g_strdup("orientation-requested");
    opts[optsIndex].num_supported = 4;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("3");
    opts[optsIndex].supported_values[1] = g_strdup("4");
    opts[optsIndex].supported_values[2] = g_strdup("5");
    opts[optsIndex].supported_values[3] = g_strdup("6");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    else
    {
        if (strcmp(opts[optsIndex].default_value, "potrait") == 0)
        {
            g_free(opts[optsIndex].default_value);
            opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
        }
        else if (strcmp(opts[optsIndex].default_value, "landscape") == 0)
        {
            g_free(opts[optsIndex].default_value);
            opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[1]);
        }
        else if (strcmp(opts[optsIndex].default_value, "reverse-landscape") == 0)
        {
            g_free(opts[optsIndex].default_value);
            opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[2]);
        }
        else if (strcmp(opts[optsIndex].default_value, "reverse-potrait") == 0)
        {
            g_free(opts[optsIndex].default_value);
            opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[3]);
        }
        else
        {
            g_free(opts[optsIndex].default_value);
            opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
        }
    }
    optsIndex++;

    /* Add the page-border option */
    opts[optsIndex].option_name = g_strdup("page-border");
    opts[optsIndex].num_supported = 5;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("none");
    opts[optsIndex].supported_values[1] = g_strdup("single");
    opts[optsIndex].supported_values[2] = g_strdup("single-thick");
    opts[optsIndex].supported_values[3] = g_strdup("double");
    opts[optsIndex].supported_values[4] = g_strdup("double-thick");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    optsIndex++;

    /* Add the page-delivery option */
    opts[optsIndex].option_name = g_strdup("page-delivery");
    opts[optsIndex].num_supported = 2;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("same-order");
    opts[optsIndex].supported_values[1] = g_strdup("reverse-order");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    optsIndex++;

    /* Add the page-set option */
    opts[optsIndex].option_name = g_strdup("page-set");
    opts[optsIndex].num_supported = 3;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("all");
    opts[optsIndex].supported_values[1] = g_strdup("even");
    opts[optsIndex].supported_values[2] = g_strdup("odd");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    optsIndex++;

    /* Add the position option */
    opts[optsIndex].option_name = g_strdup("position");
    opts[optsIndex].num_supported = 9;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("center");
    opts[optsIndex].supported_values[1] = g_strdup("top");
    opts[optsIndex].supported_values[2] = g_strdup("bottom");
    opts[optsIndex].supported_values[3] = g_strdup("left");
    opts[optsIndex].supported_values[4] = g_strdup("right");
    opts[optsIndex].supported_values[5] = g_strdup("top-left");
    opts[optsIndex].supported_values[6] = g_strdup("top-right");
    opts[optsIndex].supported_values[7] = g_strdup("bottom-left");
    opts[optsIndex].supported_values[8] = g_strdup("bottom-right");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    optsIndex++;

    /* Add the print-scaling option */
    opts[optsIndex].option_name = g_strdup("print-scaling");
    opts[optsIndex].num_supported = 5;
    opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
    opts[optsIndex].supported_values[0] = g_strdup("auto");
    opts[optsIndex].supported_values[1] = g_strdup("auto-fit");
    opts[optsIndex].supported_values[2] = g_strdup("fill");
    opts[optsIndex].supported_values[3] = g_strdup("fit");
    opts[optsIndex].supported_values[4] = g_strdup("none");
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup(opts[optsIndex].supported_values[0]);
    }
    optsIndex++;

    /* Add the billing-info option */
    opts[optsIndex].option_name = g_strdup("billing-info");
    opts[optsIndex].num_supported = 0;
    opts[optsIndex].supported_values = NULL;
    opts[optsIndex].default_value = get_default(p, opts[optsIndex].option_name);
    if (strcmp(opts[optsIndex].default_value, "NA") == 0)
    {
        g_free(opts[optsIndex].default_value);
        opts[optsIndex].default_value = g_strdup("");
    }
    optsIndex++;

    /* Correct the print-quality option */
    for (i = 0; i < optsIndex; i++)
    {
        if (strcmp(opts[i].option_name, "print-quality") == 0)
        {
            for (j = 0; j < opts[i].num_supported; j++)
            {
                if (strcasecmp(opts[i].supported_values[j], "draft") == 0)
                {
                    free(opts[i].supported_values[j]);
                    opts[i].supported_values[j] = g_strdup("3");
                    continue;
                }
                if (strcasecmp(opts[i].supported_values[j], "normal") == 0)
                {
                    free(opts[i].supported_values[j]);
                    opts[i].supported_values[j] = g_strdup("4");
                    continue;
                }
                if (strcasecmp(opts[i].supported_values[j], "high") == 0)
                {
                    free(opts[i].supported_values[j]);
                    opts[i].supported_values[j] = g_strdup("5");
                    continue;
                }
            }

            if (strcasecmp(opts[i].default_value, "draft") == 0)
            {
                free(opts[i].default_value);
                opts[i].default_value = g_strdup("3");
                continue;
            }
            if (strcasecmp(opts[i].default_value, "normal") == 0)
            {
                free(opts[i].default_value);
                opts[i].default_value = g_strdup("4");
                continue;
            }
            if (strcasecmp(opts[i].default_value, "high") == 0)
            {
                free(opts[i].default_value);
                opts[i].default_value = g_strdup("5");
                continue;
            }

            break;
        }
    }

    *options = (Option *) realloc(opts, sizeof(Option) * optsIndex);
    g_free(option_names);
    return optsIndex;
}

/* Options cpdb-backend-cups synthesizes itself (no matching IPP attribute),
 * with their true type stated explicitly rather than inferred. */
static const char *const cpdb_hardcoded_enum_options[] = {
    "booklet", "ipp-attribute-fidelity", "job-sheets",
    "multiple-document-handling", "number-up", "number-up-layout",
    "orientation-requested", "page-border", "page-delivery",
    "page-set", "position", "print-scaling"
};

/* Single-choice options that must still be reported even though
 * num_supported == 1, because they carry geometry/color info the
 * frontend needs regardless of choice count. Hardcoded per-backend. */
static const char *const cpdb_capability_exceptions[] = {
    "media", "media-source", "media-type", "media-col",
    "print-color-mode", "media-top-margin", "media-bottom-margin",
    "media-left-margin", "media-right-margin"
};

static gboolean cpdb_is_hardcoded_enum(const char *name)
{
    for (size_t i = 0; i < G_N_ELEMENTS(cpdb_hardcoded_enum_options); i++)
        if (strcmp(name, cpdb_hardcoded_enum_options[i]) == 0)
            return TRUE;
    return FALSE;
}

static gboolean cpdb_is_capability_exception(const char *name)
{
    for (size_t i = 0; i < G_N_ELEMENTS(cpdb_capability_exceptions); i++)
        if (strcmp(name, cpdb_capability_exceptions[i]) == 0)
            return TRUE;
    return FALSE;
}

static CapabilityType cpdb_capability_type_from_ipp(ipp_attribute_t *attr,
                                                    const char *option_name)
{
    if (cpdb_is_hardcoded_enum(option_name))
        return CPDB_CAP_ENUM;
    if (!attr)
        return CPDB_CAP_STRING;

    switch (ippGetValueTag(attr))
    {
    case IPP_TAG_BOOLEAN:    return CPDB_CAP_BOOLEAN;
    case IPP_TAG_INTEGER:    return CPDB_CAP_INTEGER;
    case IPP_TAG_RANGE:      return CPDB_CAP_RANGE;
    case IPP_TAG_ENUM:       return CPDB_CAP_ENUM;
    case IPP_TAG_KEYWORD:
    case IPP_TAG_NAME:       return CPDB_CAP_KEYWORD;
    case IPP_TAG_RESOLUTION: return CPDB_CAP_RESOLUTION;
    default:                 return CPDB_CAP_STRING;
    }
}

/*
 * Reads type directly off the IPP attribute (ippGetValueTag/ippGetRange) at
 * the same point get_all_options() calls extract_ipp_attribute() — before
 * the type gets flattened into a string. Then drops single-choice entries
 * unless they're on the hardcoded exception list, per the CUPS backend's
 * own filtering responsibility (nothing changes in GetAllOptions/Option).
 *
 * The capabilities describe the options of the IPP layer only.  The vendor
 * options of a PPD are not part of them: they are not IPP attributes, so
 * they have no type, no range and no IPP default.  The option list of
 * GetAllOptions() carries them (with the choices and the human-readable
 * text of the PPD), which is what the print dialog of the frontend uses.
 */
int get_all_capabilities(PrinterCUPS *p, Capability **caps,
                         const char *locale)
{
    ensure_dest_info(p);

    char **option_names;
    int num_options = get_job_creation_attributes(p, &option_names);

    char *additional_options[] = {"media-source", "media-type"};
    int sz = sizeof(additional_options) / sizeof(char *);
    char **tmp_names = realloc(option_names, sizeof(char *) * (num_options + sz));
    if (!tmp_names) {
        for (int k = 0; k < num_options; k++) g_free(option_names[k]);
        free(option_names);
        *caps = NULL;
        return 0;
    }
    option_names = tmp_names;
    for (int i = 0; i < sz; i++)
        option_names[num_options + i] = g_strdup(additional_options[i]);
    num_options += sz;

    Capability *raw = (Capability *)malloc(sizeof(Capability) * (num_options + 20));
    if (!raw) {
        for (int k = 0; k < num_options; k++) g_free(option_names[k]);
        free(option_names);
        *caps = NULL;
        return 0;
    }
    int rawIndex = 0;
    ipp_attribute_t *vals;

    for (int i = 0; i < num_options; i++)
    {
        if (cpdb_is_hardcoded_enum(option_names[i]))
            continue; /* handled in the hardcoded block below */

        raw[rawIndex].option_name = option_names[i];
        raw[rawIndex].human_readable_name = get_option_translation(p, option_names[i], locale);
        if (!raw[rawIndex].human_readable_name)
            raw[rawIndex].human_readable_name = g_strdup(option_names[i]);

        char *group = cpdbGetGroup(option_names[i]);
        raw[rawIndex].group_name = group;
        raw[rawIndex].human_readable_group = cpdbGetGroupTranslation2(group, locale);

        vals = cupsFindDestSupported(CUPS_HTTP_DEFAULT, p->dest, p->dinfo, option_names[i]);
        raw[rawIndex].type = cpdb_capability_type_from_ipp(vals, option_names[i]);
        raw[rawIndex].num_supported = vals ? ippGetCount(vals) : 0;

        raw[rawIndex].supported_values = cpdbNewCStringArray(raw[rawIndex].num_supported);
        raw[rawIndex].human_readable_choices = cpdbNewCStringArray(raw[rawIndex].num_supported);
        for (int j = 0; j < raw[rawIndex].num_supported; j++)
        {
            raw[rawIndex].supported_values[j] = extract_ipp_attribute(vals, j, option_names[i]);
            if (raw[rawIndex].supported_values[j] == NULL)
                raw[rawIndex].supported_values[j] = g_strdup("NA");
            raw[rawIndex].human_readable_choices[j] =
                get_choice_translation(p, option_names[i],
                                       raw[rawIndex].supported_values[j], locale);
            if (!raw[rawIndex].human_readable_choices[j])
                raw[rawIndex].human_readable_choices[j] =
                    g_strdup(raw[rawIndex].supported_values[j]);
        }

        if (raw[rawIndex].type == CPDB_CAP_RANGE && vals)
            raw[rawIndex].range_lower = ippGetRange(vals, 0, &raw[rawIndex].range_upper);
        else
        {
            raw[rawIndex].range_lower = 0;
            raw[rawIndex].range_upper = 0;
        }

        raw[rawIndex].default_value = get_default(p, option_names[i]);
        if (raw[rawIndex].default_value == NULL)
            raw[rawIndex].default_value = g_strdup("NA");

        rawIndex++;
    }

    /* Hardcoded options: type stated explicitly by whoever wrote the value,
     * reusing the same literal supported-value lists as get_all_options(). */
    static const struct { const char *name; const char *values[8]; int n; } hardcoded[] = {
        {"booklet",                     {"off","on","shuffle-only"}, 3},
        {"ipp-attribute-fidelity",      {"off","on"}, 2},
        {"job-sheets",                  {"none","classified","confidential","form",
                                          "secret","standard","topsecret","unclassified"}, 8},
        {"multiple-document-handling",  {"separate-documents-uncollated-copies",
                                          "separate-documents-collated-copies"}, 2},
        {"number-up",                   {"1","2","4","6","9","16"}, 6},
        {"number-up-layout",            {"lrtb","lrbt","rltb","rlbt","tblr","tbrl","btlr","btrl"}, 8},
        {"orientation-requested",       {"3","4","5","6"}, 4},
        {"page-border",                 {"none","single","single-thick","double","double-thick"}, 5},
        {"page-delivery",               {"same-order","reverse-order"}, 2},
        {"page-set",                    {"all","even","odd"}, 3},
        {"print-scaling",               {"auto","auto-fit","fill","fit","none"}, 5},
    };
    for (size_t h = 0; h < G_N_ELEMENTS(hardcoded); h++)
    {
        raw[rawIndex].option_name = g_strdup(hardcoded[h].name);
        char *group = cpdbGetGroup(hardcoded[h].name);
        raw[rawIndex].group_name = group;
        /* Known hardcoded CUPS options have no IPP translation endpoint;
         * use raw strings as human-readable fallback. */
        raw[rawIndex].human_readable_name = g_strdup(hardcoded[h].name);
        raw[rawIndex].human_readable_group = cpdbGetGroupTranslation2(group, locale);
        raw[rawIndex].type = CPDB_CAP_ENUM;
        raw[rawIndex].num_supported = hardcoded[h].n;
        raw[rawIndex].supported_values = cpdbNewCStringArray(hardcoded[h].n);
        raw[rawIndex].human_readable_choices = cpdbNewCStringArray(hardcoded[h].n);
        for (int j = 0; j < hardcoded[h].n; j++)
        {
            raw[rawIndex].supported_values[j] = g_strdup(hardcoded[h].values[j]);
            raw[rawIndex].human_readable_choices[j] = g_strdup(hardcoded[h].values[j]);
        }
        raw[rawIndex].range_lower = raw[rawIndex].range_upper = 0;
        raw[rawIndex].default_value = get_default(p, raw[rawIndex].option_name);
        if (strcmp(raw[rawIndex].default_value, "NA") == 0)
            raw[rawIndex].default_value = g_strdup(hardcoded[h].values[0]);
        rawIndex++;
    }
    /* "position" (9 values) kept separately: table above caps at 8 columns */
    raw[rawIndex].option_name = g_strdup("position");
    char *group = cpdbGetGroup("position");
    raw[rawIndex].group_name = group;
    raw[rawIndex].human_readable_name = g_strdup("position");
    raw[rawIndex].human_readable_group = cpdbGetGroupTranslation2(group, locale);
    raw[rawIndex].type = CPDB_CAP_ENUM;
    raw[rawIndex].num_supported = 9;
    raw[rawIndex].supported_values = cpdbNewCStringArray(9);
    raw[rawIndex].human_readable_choices = cpdbNewCStringArray(9);
    const char *position_vals[9] = {"center","top","bottom","left","right",
                                     "top-left","top-right","bottom-left","bottom-right"};
    for (int j = 0; j < 9; j++)
    {
        raw[rawIndex].supported_values[j] = g_strdup(position_vals[j]);
        raw[rawIndex].human_readable_choices[j] = g_strdup(position_vals[j]);
    }
    raw[rawIndex].range_lower = raw[rawIndex].range_upper = 0;
    raw[rawIndex].default_value = get_default(p, raw[rawIndex].option_name);
    if (strcmp(raw[rawIndex].default_value, "NA") == 0)
        raw[rawIndex].default_value = g_strdup(position_vals[0]);
    rawIndex++;

    /* Filter: drop single-choice entries unless on the exception list. */
    Capability *final = (Capability *)malloc(sizeof(Capability) * rawIndex);
    int finalIndex = 0;
    for (int i = 0; i < rawIndex; i++)
    {
        if (raw[i].num_supported <= 1 && !cpdb_is_capability_exception(raw[i].option_name))
        {
            free(raw[i].option_name);
            free(raw[i].human_readable_name);
            free(raw[i].group_name);
            free(raw[i].human_readable_group);
            for (int j = 0; j < raw[i].num_supported; j++)
            {
                free(raw[i].supported_values[j]);
                free(raw[i].human_readable_choices[j]);
            }
            free(raw[i].supported_values);
            free(raw[i].human_readable_choices);
            free(raw[i].default_value);
            continue;
        }
        final[finalIndex++] = raw[i];
    }
    free(raw);

    *caps = (Capability *)realloc(final, sizeof(Capability) * finalIndex);
    return finalIndex;
}

int get_all_media(PrinterCUPS *p, Media **medias)
{	
	ensure_dest_info(p);
	ipp_t *request = ippNewRequest(IPP_OP_GET_PRINTER_ATTRIBUTES);
	const char *uri = cupsGetOption("printer-uri-supported", 
									p->dest->num_options,
									p->dest->options);
	ippAddString(request, IPP_TAG_OPERATION, IPP_TAG_URI,
                 "printer-uri", NULL, uri);
    const char *const requested_attributes[] = {"media-col-database"};
    ippAddStrings(request, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
                  "requested-attributes", 1, NULL,
                  requested_attributes);

    ipp_t *response = cupsDoRequest(CUPS_HTTP_DEFAULT, request, "/");
    if (cupsLastError() >= IPP_STATUS_ERROR_BAD_REQUEST)
    {
        /* request failed */
        logerror("Request failed: %s\n", cupsLastErrorString());
        return 0;
    }
    
    int media_num = 0;				/** Number of unqiue media sizes **/
    Media *meds = NULL;				/** Array of unique media sizes **/

    ipp_attribute_t *mdb; // media database
    if ((mdb = ippFindAttribute(response, "media-col-database", IPP_TAG_BEGIN_COLLECTION)) != NULL)
    {
		int i, j;
		gpointer key, value;		/** Looping variables **/
		
        const char *name;			/** PWG name for a media **/
		int width, length;			/** Width and length of a media **/
		pwg_media_t *pwg_media;
		
		ipp_t *tuple; 				/** Single media entry in media-col-database **/
		ipp_t *media_size;			/** media-size collection in a media tuple **/ 
		ipp_attribute_t *attr;		/** Temporary variable for ipp attributes in a single tuple **/
		
		typedef struct Margin {
			int left;
			int right;
			int top;
			int bottom;
		} Margin;
        
        Margin *margin;				/** Single margin struct for some media size**/
		GList *margins, *listIter;	/** List of all different margins for some media size **/
		GHashTable *table;			/** [media-size]-->[margins] **/
		GHashTableIter iter;		/** For iterating over the table **/
		
		table = g_hash_table_new(g_str_hash, g_str_equal);
		
		int count = ippGetCount(mdb);
		for (int i = 0; i < count; i++)
		{
			tuple = ippGetCollection(mdb, i);
			
			attr = ippFindAttribute(tuple, "media-size", IPP_TAG_BEGIN_COLLECTION);
			media_size = ippGetCollection(attr, 0);
			attr = ippFindAttribute(media_size, "x-dimension", IPP_TAG_INTEGER);
			width = ippGetInteger(attr, 0);
			attr = ippFindAttribute(media_size, "y-dimension", IPP_TAG_INTEGER);
			length = ippGetInteger(attr, 0);

			if (width <= 0 || length <= 0)
			  continue;

			pwg_media = pwgMediaForSize(width, length);
			name = pwg_media->pwg;

			margin = g_new0(Margin, 1);

			attr = ippFindAttribute(tuple, "media-left-margin", IPP_TAG_INTEGER);
			margin->left = ippGetInteger(attr, 0);
			attr = ippFindAttribute(tuple, "media-right-margin", IPP_TAG_INTEGER);
			margin->right = ippGetInteger(attr, 0);
			attr = ippFindAttribute(tuple, "media-top-margin", IPP_TAG_INTEGER);
			margin->top = ippGetInteger(attr, 0);
			attr = ippFindAttribute(tuple, "media-bottom-margin", IPP_TAG_INTEGER);
			margin->bottom = ippGetInteger(attr, 0);
			
			margins = g_hash_table_lookup(table, name);
			margins = g_list_prepend(margins, margin);
			g_hash_table_replace(table, (gpointer) name, margins);
		}
		
		media_num = g_hash_table_size(table);
        meds = g_new0 (Media, media_num);
		
		i = 0;
		g_hash_table_iter_init(&iter, table);
		while (g_hash_table_iter_next(&iter, &key, &value))
		{
            name = (char *) key;
            pwg_media = pwgMediaForPWG(name);

			margins = (GList *) value;
            margins = g_list_reverse(margins);
            
            meds[i].name = g_strdup(name);
            meds[i].width = pwg_media->width;
            meds[i].length = pwg_media->length;
            meds[i].num_margins = g_list_length(margins);
            meds[i].margins = malloc(sizeof(int) * meds[i].num_margins * 4);
            
            j = 0;
            listIter = margins;
            while (listIter != NULL)
            {
				margin = (Margin *) listIter->data;
				
				meds[i].margins[j][0] = margin->left;
				meds[i].margins[j][1] = margin->right;
				meds[i].margins[j][2] = margin->top;
				meds[i].margins[j][3] = margin->bottom;

				free(margin);

				listIter = listIter->next;
				j++;
			}
			g_list_free(margins);
			i++;
		}

		g_hash_table_destroy(table);
	}
	
	ippDelete(response);
	
	*medias = meds;
	return media_num;
}

int get_all_capability_media(PrinterCUPS *p, CapabilityMedia **medias,
                              const char *locale)
{
    ensure_dest_info(p);
    ipp_t *request = ippNewRequest(IPP_OP_GET_PRINTER_ATTRIBUTES);
    const char *uri = cupsGetOption("printer-uri-supported",
                                    p->dest->num_options,
                                    p->dest->options);
    ippAddString(request, IPP_TAG_OPERATION, IPP_TAG_URI,
                 "printer-uri", NULL, uri);
    const char *const requested_attributes[] = {"media-col-database"};
    ippAddStrings(request, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
                  "requested-attributes", 1, NULL,
                  requested_attributes);

    ipp_t *response = cupsDoRequest(CUPS_HTTP_DEFAULT, request, "/");
    if (cupsLastError() >= IPP_STATUS_ERROR_BAD_REQUEST)
    {
        logerror("Request failed: %s\n", cupsLastErrorString());
        return 0;
    }

    int media_num = 0;
    CapabilityMedia *meds = NULL;

    ipp_attribute_t *mdb;
    if ((mdb = ippFindAttribute(response, "media-col-database", IPP_TAG_BEGIN_COLLECTION)) != NULL)
    {
        int i, j;
        gpointer key, value;

        const char *name;
        int width, length;
        pwg_media_t *pwg_media;

        ipp_t *tuple;
        ipp_t *media_size;
        ipp_attribute_t *attr;

        typedef struct Margin {
            int left;
            int right;
            int top;
            int bottom;
        } Margin;

        Margin *margin;
        GList *margins, *listIter;
        GHashTable *table;
        GHashTableIter iter;

        table = g_hash_table_new(g_str_hash, g_str_equal);

        int count = ippGetCount(mdb);
        for (int i = 0; i < count; i++)
        {
            tuple = ippGetCollection(mdb, i);

            attr = ippFindAttribute(tuple, "media-size", IPP_TAG_BEGIN_COLLECTION);
            media_size = ippGetCollection(attr, 0);
            attr = ippFindAttribute(media_size, "x-dimension", IPP_TAG_INTEGER);
            width = ippGetInteger(attr, 0);
            attr = ippFindAttribute(media_size, "y-dimension", IPP_TAG_INTEGER);
            length = ippGetInteger(attr, 0);

            if (width <= 0 || length <= 0)
              continue;

            pwg_media = pwgMediaForSize(width, length);
            name = pwg_media->pwg;

            margin = g_new0(Margin, 1);

            attr = ippFindAttribute(tuple, "media-left-margin", IPP_TAG_INTEGER);
            margin->left = ippGetInteger(attr, 0);
            attr = ippFindAttribute(tuple, "media-right-margin", IPP_TAG_INTEGER);
            margin->right = ippGetInteger(attr, 0);
            attr = ippFindAttribute(tuple, "media-top-margin", IPP_TAG_INTEGER);
            margin->top = ippGetInteger(attr, 0);
            attr = ippFindAttribute(tuple, "media-bottom-margin", IPP_TAG_INTEGER);
            margin->bottom = ippGetInteger(attr, 0);

            margins = g_hash_table_lookup(table, name);
            margins = g_list_prepend(margins, margin);
            g_hash_table_replace(table, (gpointer) name, margins);
        }

        media_num = g_hash_table_size(table);
        meds = g_new0(CapabilityMedia, media_num);

        i = 0;
        g_hash_table_iter_init(&iter, table);
        while (g_hash_table_iter_next(&iter, &key, &value))
        {
            name = (char *) key;
            pwg_media = pwgMediaForPWG(name);

            margins = (GList *) value;
            margins = g_list_reverse(margins);

            meds[i].name = g_strdup(name);
            meds[i].human_readable_name = get_option_translation(p, name, locale);
            if (!meds[i].human_readable_name)
                meds[i].human_readable_name = g_strdup(name);
            meds[i].width = pwg_media->width;
            meds[i].length = pwg_media->length;
            meds[i].num_margins = g_list_length(margins);
            meds[i].margins = malloc(sizeof(int) * meds[i].num_margins * 4);

            j = 0;
            listIter = margins;
            while (listIter != NULL)
            {
                margin = (Margin *) listIter->data;

                meds[i].margins[j][0] = margin->left;
                meds[i].margins[j][1] = margin->right;
                meds[i].margins[j][2] = margin->top;
                meds[i].margins[j][3] = margin->bottom;

                free(margin);

                listIter = listIter->next;
                j++;
            }
            g_list_free(margins);
            i++;
        }

        g_hash_table_destroy(table);
    }

    ippDelete(response);

    *medias = meds;
    return media_num;
}

int add_media_to_options(PrinterCUPS *p, Media *medias, int media_count, Option **options, int count)
{
    int i, j;							/** Looping variables **/
    int num_media;						/** Variable for number of "media" supported using CUPS call **/
    char *media_name;					/** Variable for media name **/
    int optsIndex = count;				/** Index for fillings options **/
    ipp_t *media_col;				/** media_col collection in IPP request **/
    ipp_attribute_t *vals, *default_val, *attr;

    count += 5;	/** "media", "media-{top, bottom, left, right}-margins" **/
    Option *opts = *options;
    
    opts = realloc(opts, sizeof(Option) * count);
    
     /* Add the media option */
    opts[optsIndex].option_name = g_strdup("media");
	opts[optsIndex].num_supported = media_count;
	opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported + 2);	/** 2 extra for custom_min and custom_max sizes **/
	for (i = 0; i < opts[optsIndex].num_supported; i++)
    {
        opts[optsIndex].supported_values[i] = g_strdup(medias[i].name);
    }

    opts[optsIndex].default_value = get_default(p, "media");
    if (opts[optsIndex].default_value == NULL)
    {
        opts[optsIndex].default_value = g_strdup("NA");
    }
    
    /** Add custom_min and custom_max media if they exist **/
    vals = cupsFindDestSupported(CUPS_HTTP_DEFAULT, p->dest, p->dinfo, "media");
    if (vals)
		num_media = ippGetCount(vals);
	else
		num_media = 0;
	
	for (j = 0; j < num_media && i < (media_count + 2); j++)
	{
		media_name = extract_ipp_attribute(vals, i, "media");
		
		if (media_name == NULL)
			continue;
		
		if (strncmp(media_name, "custom_min", 10) == 0 || strncmp(media_name, "custom_max", 10) == 0)
		{
            opts[optsIndex].supported_values[i] = g_strdup(media_name);
			i++;
		}
		
		free(media_name);
	}
	opts[optsIndex].num_supported = media_count = i;
	
	optsIndex++;
    
    /* Add the media-{top,left,right,bottom}-margin option */
    char def[16];
    char *attrs[] = {"media-left-margin", "media-bottom-margin", "media-top-margin", "media-right-margin"};

    default_val = cupsFindDestDefault(CUPS_HTTP_DEFAULT, p->dest, p->dinfo, "media-col");
    
    for (i = 0; i < 4; i++) // for each attr in attrs
    {
        vals = cupsFindDestSupported(CUPS_HTTP_DEFAULT, p->dest, p->dinfo, attrs[i]);
        opts[optsIndex].option_name = g_strdup(attrs[i]);
        if (vals)
            opts[optsIndex].num_supported = ippGetCount(vals);
        else
            opts[optsIndex].num_supported = 0;

        opts[optsIndex].supported_values = cpdbNewCStringArray(opts[optsIndex].num_supported);
        for (j = 0; j < opts[optsIndex].num_supported; j++)
        {
            opts[optsIndex].supported_values[j] = extract_ipp_attribute(vals, j, attrs[i]);
            if (opts[optsIndex].supported_values[j] == NULL)
            {
                opts[optsIndex].supported_values[j] = g_strdup("NA");
            }
        }

        media_col = ippGetCollection(default_val, 0);
        attr = ippFindAttribute(media_col, attrs[i], IPP_TAG_INTEGER);
        snprintf(def, 16, "%d", ippGetInteger(attr, 0));

        opts[optsIndex].default_value = g_strdup(def);
        if (opts[optsIndex].default_value == NULL)
        {
            opts[optsIndex].default_value = g_strdup("NA");
        }

        optsIndex++;
    }

    *options = opts;
    return count;
}
const char *get_printer_state(PrinterCUPS *p)
{
    const char *str = NULL;
    ensure_dest_info(p);
    ipp_t *request = ippNewRequest(IPP_OP_GET_PRINTER_ATTRIBUTES);
    const char *uri = cupsGetOption("printer-uri-supported",
                                    p->dest->num_options,
                                    p->dest->options);
    ippAddString(request, IPP_TAG_OPERATION, IPP_TAG_URI,
                 "printer-uri", NULL, uri);
    const char *const requested_attributes[] = {"printer-state"};
    ippAddStrings(request, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
                  "requested-attributes", 1, NULL,
                  requested_attributes);

    ipp_t *response = cupsDoRequest(CUPS_HTTP_DEFAULT, request, "/");
    if (cupsLastError() >= IPP_STATUS_ERROR_BAD_REQUEST)
    {
        /* request failed */
        logerror("Request failed: %s\n", cupsLastErrorString());
        return "NA";
    }

    ipp_attribute_t *attr;
    if ((attr = ippFindAttribute(response, "printer-state",
                                 IPP_TAG_ENUM)) != NULL)
    {
        int state = ippGetInteger(attr, 0);
        logdebug("printer-state=%d\n", state);
        if (state >= 0 && state < 6)
            str = map->state[state];
        else
            str = "NA";
    }
    return str;
}

void backend_obj_wait_for_print_threads(BackendObj *b)
{
    /* Never block shutdown forever: a print thread may be stuck waiting for
     * a client that disconnected without ever connecting to its socket. */
    gint64 deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
    g_mutex_lock(&b->print_threads_mutex);
    while (b->active_print_threads > 0)
    {
        logdebug("Waiting for %d active print thread(s) to finish...\n",
                 b->active_print_threads);
        if (!g_cond_wait_until(&b->print_threads_cond, &b->print_threads_mutex,
                               deadline)) {
            logwarn("Timed out waiting for print threads; %d still active\n",
                    b->active_print_threads);
            break;
        }
    }
    g_mutex_unlock(&b->print_threads_mutex);
}


int
settings_to_cups_options(PrinterCUPS *p, GVariant *settings, int num_settings,
                         cups_option_t **out)
{
    cups_option_t *options = NULL;
    int num_options = 0;
    GVariantIter *iter;
    char *option_name = NULL;
    char *option_value = NULL;
    gboolean more = FALSE;
    int i;

    if (num_settings <= 0)
    {
        *out = NULL;
        return 0;
    }

    g_variant_get(settings, "a(ss)", &iter);
    for (i = 0; i < num_settings; i++)
    {
        more = g_variant_iter_loop(iter, "(ss)", &option_name, &option_value);
        if (!more)
            break;
        logdebug(" %s : %s\n", option_name, option_value);
#if CUPS_VERSION_MAJOR < 3
        if (p)
            num_options = add_ipp_and_ppd_option(p, option_name, option_value,
                                                 num_options, &options);
        else
#endif
            num_options = cupsAddOption(option_name, option_value, num_options, &options);
    }
    if (more)
    {
        g_free(option_name);
        g_free(option_value);
    }
    g_variant_iter_free(iter);
    *out = options;
    return num_options;
}

void print_socket(PrinterCUPS *p, int num_settings, GVariant *settings,
                  char *job_id_str, char *socket_path, const char *title,
                  char *error_msg, int error_msg_len, BackendObj *b)
{
    ensure_dest_info(p);
    cups_option_t *options = NULL;
    error_msg[0] = '\0';
    int num_options = settings_to_cups_options(p, settings, num_settings, &options);
   
   
    // Prepare the socket connection
    
    int socket_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if(socket_fd ==-1) {
   	    logwarn("Error creating socket");
	    return;
    }
    int socket_option = 1;
    setsockopt(socket_fd, SOL_SOCKET, SO_REUSEADDR, &socket_option,
    sizeof(socket_option));

    /*
     * If a frontend requests a socket print and then dies, accept() would
     * otherwise wait forever and keep both the print thread and backend
     * shutdown blocked. Bound the wait for the client to connect.
     */
    struct timeval accept_timeout = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &accept_timeout,
               sizeof(accept_timeout));
     
    // Create base directories
    const char *base = getenv("XDG_RUNTIME_DIR");
    if (base == NULL) {
        base = getenv("HOME");
        if (base == NULL) {
            logwarn("Both HOME and XDG_RUNTIME_DIR environment variables are not set\n");
            close(socket_fd);
            cupsFreeOptions(num_options, options);
            return;
        }
    }

    char socket_dir[512];
    snprintf(socket_dir, sizeof(socket_dir), "%s/cpdb" , base);
    if(mkdir(socket_dir, 0700) == -1 && errno != EEXIST){
    	logwarn("Error creating base directory");
    }

    // Create the CUPS JOB
    int job_id = 0;
    if(cupsCreateDestJob(CUPS_HTTP_DEFAULT, p->dest, p->dinfo, &job_id, title,
   num_options, options) != IPP_STATUS_OK) {
	    logwarn("job not created: %s\n" , cupsLastErrorString());
        snprintf(error_msg, error_msg_len, "job not created: %s", cupsLastErrorString());
        close(socket_fd);
        cupsFreeOptions(num_options, options);
	   return;
    }

     // Prepare the socket Path
     snprintf(job_id_str, JOB_ID_BUFLEN,"%d", job_id);
     snprintf(socket_path, SOCKET_PATH_BUFLEN, "%s/cups-%s.sock", socket_dir, job_id_str);
     p->stream_socket_path = g_strdup(socket_path);

     // Bind and listen
     struct sockaddr_un server_addr;
     memset(&server_addr, 0, sizeof(server_addr));
     server_addr.sun_family = AF_UNIX;
     snprintf(server_addr.sun_path, sizeof(server_addr.sun_path), "%s",
              socket_path);
     unlink(socket_path);

     if (bind(socket_fd, (struct sockaddr *)&server_addr , sizeof(server_addr)) == -1){
        logwarn("Bind failed");
        cancel_created_job(p->dest, job_id);
        close(socket_fd);
        cupsFreeOptions(num_options, options);
        return;
    } 
    if(listen(socket_fd, 1) == -1) {
        logwarn("listen failed");
        cancel_created_job(p->dest, job_id);
        close(socket_fd);
        cupsFreeOptions(num_options, options);
        return;
    }

   // Create a struct to pass data to the thread
    PrintDataThreadData *thread_data = g_malloc(sizeof(PrintDataThreadData));
    cupsCopyDest(p->dest, 0, &thread_data->dest);
    thread_data->job_id     = job_id;
    thread_data->num_options = num_options;
    thread_data->options    = options;
    thread_data->use_fd    = 0;
    thread_data->socket_fd  = socket_fd; /* legacy: thread must call accept() */
    snprintf(thread_data->title, sizeof(thread_data->title), "%s", title);

    /* Increment active thread count and set up thread synchronization fields */
    g_mutex_lock(&b->print_threads_mutex);
    b->active_print_threads++;
    g_mutex_unlock(&b->print_threads_mutex);

    thread_data->print_threads_mutex  = &b->print_threads_mutex;
    thread_data->print_threads_cond   = &b->print_threads_cond;
    thread_data->active_print_threads = &b->active_print_threads;

    // Create a thread for handling data transfer to CUPS
    pthread_t thread;
    if (pthread_create(&thread, NULL, print_data_thread, thread_data) != 0) {
        logwarn("Error creating thread");
        cancel_created_job(p->dest, job_id);
        g_mutex_lock(&b->print_threads_mutex);
        b->active_print_threads--;
        g_mutex_unlock(&b->print_threads_mutex);
        close(socket_fd);
        cupsFreeOptions(num_options, options);
        cupsFreeDests(1, thread_data->dest);
        g_free(thread_data);
    } else {
        // Detach the thread to allow it to run independently
        pthread_detach(thread);
	}
    

}

void print_fd(PrinterCUPS *p, int num_settings, GVariant *settings,
              char *job_id_str, int *peer_fd, const char *title,
              char *error_msg, int error_msg_len, BackendObj *b)
{
    ensure_dest_info(p);
    cups_option_t *options = NULL;
    error_msg[0] = '\0';
    *peer_fd = -1;
    int num_options = settings_to_cups_options(p, settings, num_settings, &options);

    /* Create the CUPS job to obtain a job ID */
    int job_id = 0;
    if (cupsCreateDestJob(CUPS_HTTP_DEFAULT, p->dest, p->dinfo,
                          &job_id, title, num_options, options)
            != IPP_STATUS_OK)
    {
        logwarn("print_fd: job not created: %s\n", cupsLastErrorString());
        snprintf(error_msg, error_msg_len,
                 "job not created: %s", cupsLastErrorString());
        cupsFreeOptions(num_options, options);
        return;
    }

    snprintf(job_id_str, JOB_ID_BUFLEN, "%d", job_id);

    /*
     * Create a connected socket pair.
     *
     *   sv[0] — backend data thread reads print data from here.
     *   sv[1] — returned as *peer_fd; D-Bus handler passes this to
     *            the frontend via UnixFD. Frontend writes print data
     *            into it and closes it when done.
     */
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == -1)
    {
        logwarn("print_fd: socketpair failed: %s\n", strerror(errno));
        snprintf(error_msg, error_msg_len,
                 "socketpair failed: %s", strerror(errno));
        cancel_created_job(p->dest, job_id);
        cupsFreeOptions(num_options, options);
        return;
    }

    PrintDataThreadData *thread_data = g_malloc(sizeof(PrintDataThreadData));
    cupsCopyDest(p->dest, 0, &thread_data->dest);
    thread_data->job_id      = job_id;
    thread_data->num_options = num_options;
    thread_data->options     = options;
    thread_data->socket_fd   = sv[0];   /* backend reads from here */
    thread_data->use_fd      = 1;       /* already connected, skip accept() */
    snprintf(thread_data->title, sizeof(thread_data->title), "%s", title);

    /* Increment active thread count and set up thread synchronization fields */
    g_mutex_lock(&b->print_threads_mutex);
    b->active_print_threads++;
    g_mutex_unlock(&b->print_threads_mutex);

    thread_data->print_threads_mutex  = &b->print_threads_mutex;
    thread_data->print_threads_cond   = &b->print_threads_cond;
    thread_data->active_print_threads = &b->active_print_threads;

    pthread_t thread;
    if (pthread_create(&thread, NULL, print_data_thread, thread_data) != 0)
    {
        logwarn("print_fd: pthread_create failed\n");
        cancel_created_job(p->dest, job_id);
        g_mutex_lock(&b->print_threads_mutex);
        b->active_print_threads--;
        g_mutex_unlock(&b->print_threads_mutex);
        close(sv[0]);
        close(sv[1]);
        cupsFreeOptions(num_options, options);
        cupsFreeDests(1, thread_data->dest);
        g_free(thread_data);
        snprintf(error_msg, error_msg_len, "failed to create print thread");
        return;
    }

    pthread_detach(thread);
    *peer_fd = sv[1];   /* frontend writes print data into this */
}

/*
 * Forward print data from the client fd to CUPS and finish the document.
 * Returns TRUE only when the document was finished successfully.
 * The connected client fd is closed here on every path.
 */
static gboolean stream_print_data(PrintDataThreadData *thread_data,
                                  cups_dinfo_t *dinfo, char *buffer)
{
    int client_fd;

    if (thread_data->use_fd) {
        client_fd = thread_data->socket_fd;
    } else {
        client_fd = accept(thread_data->socket_fd, NULL, NULL);
        if (client_fd == -1) {
            logwarn("print_data_thread: accept failed: %s\n", strerror(errno));
            return FALSE;
        }
    }

    /*
     * cupsStartDestDocument begins a chunked HTTP POST on this thread's
     * CUPS_HTTP_DEFAULT connection. cupsWriteRequestData and
     * cupsFinishDestDocument must be called on the same thread to continue
     * and finish that same HTTP POST - CUPS_HTTP_DEFAULT is per-thread
     * (stored in _cups_globals_t), so mixing threads here would use a
     * different connection and corrupt the stream.
     *
     * We start the document only after obtaining the client fd (after
     * accept() for the legacy path, or directly for the FD path). For
     * the FD path this is critical: the frontend receives sv[1] over
     * D-Bus asynchronously and may not have started writing yet. Opening
     * the CUPS HTTP POST before any data is available risks a CUPS
     * server-side timeout ("No file in print request"). By deferring
     * cupsStartDestDocument until the client fd is ready, the first
     * cupsWriteRequestData call follows immediately with no gap.
     */
    if (cupsStartDestDocument(CUPS_HTTP_DEFAULT,
                              thread_data->dest, dinfo,
                              thread_data->job_id,
                              thread_data->title,
                              CUPS_FORMAT_AUTO,
                              thread_data->num_options,
                              thread_data->options,
                              1) != HTTP_STATUS_CONTINUE) {
        logerror("print_data_thread: could not start document: %s\n",
                 cupsLastErrorString());
        close(client_fd);
        return FALSE;
    }

    /* Read print data from the socket and forward it to CUPS */
    ssize_t bytes_read;
    gboolean failed = FALSE;
    while ((bytes_read = read(client_fd, buffer, 65536)) != 0) {
        if (bytes_read < 0) {
            if (errno == EINTR)
                continue;
            logerror("print_data_thread: error reading print data: %s\n",
                     strerror(errno));
            failed = TRUE;
            break;
        }
        if (cupsWriteRequestData(CUPS_HTTP_DEFAULT, buffer, bytes_read)
                != HTTP_STATUS_CONTINUE) {
            logerror("print_data_thread: error writing print data: %s\n",
                     cupsLastErrorString());
            failed = TRUE;
            break;
        }
    }
    close(client_fd);

    /* Do not finish a document whose transfer failed. */
    if (failed)
        return FALSE;

    /* Finalise the document and report the result */
    if (cupsFinishDestDocument(CUPS_HTTP_DEFAULT,
                               thread_data->dest, dinfo) != IPP_STATUS_OK) {
        logerror("Document send failed: %s\n", cupsLastErrorString());
        return FALSE;
    }

    logdebug("Document send succeeded.\n");
    return TRUE;
}

static void *print_data_thread(void *data) {
    PrintDataThreadData *thread_data = (PrintDataThreadData *)data;
    char *buffer = g_malloc(65536);
    gboolean success = FALSE;

    /*
     * Use CUPS_HTTP_DEFAULT so the CUPS library connects to cupsd via the
     * Unix domain socket on this thread. The kernel then automatically
     * vouches for our UID via peer credentials (SO_PEERCRED), satisfying
     * the authenticated CUPS policy without needing a password or Kerberos
     * ticket. Using p->http here would fail because that is a TCP connection
     * where peer credential auth is impossible.
     */
    cups_dinfo_t *dinfo = cupsCopyDestInfo(CUPS_HTTP_DEFAULT, thread_data->dest);
    if (dinfo == NULL) {
        logerror("print_data_thread: could not get dest info: %s\n",
                 cupsLastErrorString());
        /* No document was started; close the socket in both paths. */
        close(thread_data->socket_fd);
    } else {
        success = stream_print_data(thread_data, dinfo, buffer);
        cupsFreeDestInfo(dinfo);
        /*
         * In the legacy path this is the listening socket; the connected
         * fd was already closed by stream_print_data().
         */
        if (!thread_data->use_fd)
            close(thread_data->socket_fd);
    }

    /* A job that never became a complete document must not stay in cupsd. */
    if (!success)
        cancel_created_job(thread_data->dest, thread_data->job_id);

    cupsFreeOptions(thread_data->num_options, thread_data->options);
    cupsFreeDests(1, thread_data->dest);
    g_free(buffer);

    /* Save synchronization fields before freeing */
    GMutex *mtx  = thread_data->print_threads_mutex;
    GCond  *cond = thread_data->print_threads_cond;
    int    *cnt  = thread_data->active_print_threads;
    g_free(thread_data);
    /* Decrement active thread count and signal waiters */
    if (cnt) {
        g_mutex_lock(mtx);
        (*cnt)--;
        g_cond_broadcast(cond);
        g_mutex_unlock(mtx);
    }
    return NULL;
}

void printAllJobs(PrinterCUPS *p)
{
    ensure_dest_info(p);
    cups_job_t *jobs;
    int num_jobs = cupsGetJobs2(CUPS_HTTP_DEFAULT, &jobs, p->name, 1, CUPS_WHICHJOBS_ALL);
    for (int i = 0; i < num_jobs; i++)
    {
        print_job(&jobs[i]);
    }
}

/**********Dialog related funtions ****************/
Dialog *get_new_Dialog()
{
    Dialog *d = g_new(Dialog, 1);
    d->cancel = 0;
    d->hide_remote = FALSE;
    d->hide_temp = FALSE;
    d->keep_alive = FALSE;
    d->printers = g_hash_table_new_full(g_str_hash, g_str_equal,
                                        (GDestroyNotify)free_string,
                                        (GDestroyNotify)free_PrinterCUPS);
    return d;
}

void free_Dialog(Dialog *d)
{
    logdebug("freeing dialog..\n");
    g_hash_table_destroy(d->printers);
    g_free(d);
}

/*********Mappings********/
Mappings *get_new_Mappings()
{
    Mappings *m = (Mappings *)(malloc(sizeof(Mappings)));
    if (m == NULL)
        return NULL;
    for (int i = 0; i < 6; i ++)
        m->state[i] = "NA";
    m->state[3] = CPDB_STATE_IDLE;
    m->state[4] = CPDB_STATE_PRINTING;
    m->state[5] = CPDB_STATE_STOPPED;

    m->orientation[atoi(CUPS_ORIENTATION_LANDSCAPE)] = CPDB_ORIENTATION_LANDSCAPE;
    m->orientation[atoi(CUPS_ORIENTATION_PORTRAIT)] = CPDB_ORIENTATION_PORTRAIT;
    return m;
}

/*****************CUPS and IPP helpers*********************/
const char *cups_printer_state(cups_dest_t *dest)
{
    //cups_dest_t *dest = cupsGetNamedDest(CUPS_HTTP_DEFAULT, printer_name, NULL);
    g_assert_nonnull(dest);
    const char *state = cupsGetOption("printer-state", dest->num_options,
                                      dest->options);
    if (state == NULL)
        return "NA";
    int idx = state[0] - '0';
    if (idx < 0 || idx >= 6)
        return "NA";
    return map->state[idx];
}

gboolean cups_is_accepting_jobs(cups_dest_t *dest)
{

    g_assert_nonnull(dest);
    const char *val = cupsGetOption("printer-is-accepting-jobs", dest->num_options,
                                    dest->options);

    return cpdbGetBoolean(val);
}

void cups_get_Resolution(cups_dest_t *dest, int *xres, int *yres)
{
    http_t *http = cupsConnectDest(dest, CUPS_DEST_FLAGS_NONE, 500, NULL, NULL, 0, NULL, NULL);
    g_assert_nonnull(http);
    cups_dinfo_t *dinfo = cupsCopyDestInfo(http, dest);
    g_assert_nonnull(dinfo);
    ipp_attribute_t *attr = cupsFindDestDefault(http, dest, dinfo, "printer-resolution");
    ipp_res_t units;
    *xres = ippGetResolution(attr, 0, yres, &units);
}

cpdb_dest_cb_ret_t add_printer_to_ht(void *user_data, unsigned flags, cups_dest_t *dest)
{
    GHashTable *h = (GHashTable *)user_data;
    char *printername = get_printer_name_for_cups_dest(dest);
    cups_dest_t *dest_copy = NULL;
    cupsCopyDest(dest, 0, &dest_copy);
    g_hash_table_insert(h, printername, dest_copy);

    return 1;
}
cpdb_dest_cb_ret_t add_printer_to_ht_no_temp(void *user_data, unsigned flags, cups_dest_t *dest)
{
    if (cups_is_temporary(dest))
        return 1;
    GHashTable *h = (GHashTable *)user_data;
    char *printername = get_printer_name_for_cups_dest(dest);
    cups_dest_t *dest_copy = NULL;
    cupsCopyDest(dest, 0, &dest_copy);
    g_hash_table_insert(h, printername, dest_copy);
    return 1;
}

cpdb_dest_cb_ret_t add_printer_to_ht_no_remote(void *user_data, unsigned flags, cups_dest_t *dest)
{
    if (cups_is_remote(dest))
        return 1;
    GHashTable *h = (GHashTable *)user_data;
    char *printername = get_printer_name_for_cups_dest(dest);
    cups_dest_t *dest_copy = NULL;
    cupsCopyDest(dest, 0, &dest_copy);
    g_hash_table_insert(h, printername, dest_copy);
    return 1;
}

GHashTable *cups_get_printers(gboolean notemp, gboolean noremote)
{
    cups_dest_cb_t cb = add_printer_to_ht;
    unsigned type = 0, mask = 0;
    if (noremote)
    {
        cb = add_printer_to_ht_no_remote;
    }
    if (notemp)
    {
        cb = add_printer_to_ht_no_temp;
    }

    GHashTable *printers_ht = g_hash_table_new(g_str_hash, g_str_equal);
    cupsEnumDests(CUPS_DEST_FLAGS_NONE,
                  3000,         //timeout
                  NULL,         //cancel
                  type,         //TYPE
                  mask,         //MASK
                  cb,           //function
                  printers_ht); //user_data

    return printers_ht;
}
GHashTable *cups_get_all_printers()
{
    logdebug("all printers\n");
    // to do : fix
    GHashTable *printers_ht = g_hash_table_new(g_str_hash, g_str_equal);
    cupsEnumDests(CUPS_DEST_FLAGS_NONE,
                  3000,              //timeout
                  NULL,              //cancel
                  0,                 //TYPE
                  0,                 //MASK
                  add_printer_to_ht, //function
                  printers_ht);      //user_data

    return printers_ht;
}
GHashTable *cups_get_local_printers()
{
    logdebug("local printers\n");
    //to do: fix
    GHashTable *printers_ht = g_hash_table_new(g_str_hash, g_str_equal);
    cupsEnumDests(CUPS_DEST_FLAGS_NONE,
                  1200,                //timeout
                  NULL,                //cancel
                  CUPS_PRINTER_LOCAL,  //TYPE
                  CUPS_PRINTER_REMOTE, //MASK
                  add_printer_to_ht,   //function
                  printers_ht);        //user_data

    return printers_ht;
}
char *cups_retrieve_string(cups_dest_t *dest, const char *option_name)
{
    /** this funtion is kind of a wrapper , to ensure that the return value is never NULL
    , as that can cause the backend to segFault
    **/
    g_assert_nonnull(dest);
    g_assert_nonnull(option_name);
    char *ans = NULL;
    ans = g_strdup(cupsGetOption(option_name, dest->num_options, dest->options));

    if (ans)
        return ans;

    return g_strdup("NA");
}

gboolean cups_is_temporary(cups_dest_t *dest)
{
    g_assert_nonnull(dest);
    if (cupsGetOption("printer-uri-supported", dest->num_options, dest->options))
        return FALSE;
    return TRUE;
}

char *extractHostFromURI(const char *uri) {
    const char *host_start, *host_end;
    char *host = NULL;

    //Check for NULL input
    if (uri == NULL){
        return NULL;
    }
    // Find the start of the host part
    host_start = strstr(uri, "://");
    if (host_start != NULL) {
        host_start += 3; // Move past "://"
    } else {
        return NULL;
    }

    // Find the end of the host part
    const char *slash_pos = strchr(host_start, '/');
    const char *colon_pos = strchr(host_start, ':');

    if (slash_pos == NULL && colon_pos == NULL) {
        host_end = host_start + strlen(host_start); // If no "/" or ":", host extends to end of string
    } else if (slash_pos == NULL) {
        host_end = colon_pos;
    } else if (colon_pos == NULL) {
        host_end = slash_pos;
    } else {
        host_end = (slash_pos < colon_pos) ? slash_pos : colon_pos;
    }

    // Allocate memory for the host part
    host = (char *)malloc(host_end - host_start + 1);
    if (host != NULL) {
        // Copy the host part
        strncpy(host, host_start, host_end - host_start);
        host[host_end - host_start] = '\0'; // Null-terminate the string
    }

    return host;
}

gboolean checkRemote(const char *uri) {
    //GET LOCALHOST ADDRESSES
    char hostname[1024];

    // Get the hostname of the local machine
    if (gethostname(hostname, sizeof(hostname)) == -1) {
        logwarn("Error in gethostname");
        return 1;
    }

    strcat(hostname, ".local");

    // Get the network IP addresses associated with the hostname
    struct addrinfo hints, *res, *p;
    int status;
    int num_addresses = 0;
    AddressList addresses[MAX_ADDRESSES];

    // Get the IPv4 addresses associated with the hostname
    {

        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET; // IPv4
        hints.ai_socktype = SOCK_STREAM;

        if ((status = getaddrinfo(hostname, NULL, &hints, &res)) != 0) {
            fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(status));
            return 1;
        }

        // Iterate over the linked list of addrinfo structures
        for (p = res; p != NULL && num_addresses < MAX_ADDRESSES; p = p->ai_next) {
            inet_ntop(p->ai_family, &((struct sockaddr_in *)p->ai_addr)->sin_addr, addresses[num_addresses].ipstr, sizeof(addresses[num_addresses].ipstr));
            addresses[num_addresses].family = p->ai_family;
            num_addresses++;
        }

        freeaddrinfo(res); // Free the linked list
    }

    // Get the IPv6 addresses associated with the hostname
    {

        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET6; // IPv6
        hints.ai_socktype = SOCK_STREAM;

        if ((status = getaddrinfo(hostname, NULL, &hints, &res)) != 0) {
            fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(status));
            return 1;
        }

        // Iterate over the linked list of addrinfo structures
        for (p = res; p != NULL && num_addresses < MAX_ADDRESSES; p = p->ai_next) {
            inet_ntop(p->ai_family, &((struct sockaddr_in6 *)p->ai_addr)->sin6_addr, addresses[num_addresses].ipstr, sizeof(addresses[num_addresses].ipstr));
            addresses[num_addresses].family = p->ai_family;
            num_addresses++;
        }

        freeaddrinfo(res); // Free the linked list
    }

    // COMPARE LOCAL IP ADDRESSES WITH THAT OF THE URI
    struct addrinfo *uri_res;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    const char* new_uri = extractHostFromURI(uri);

    if ((status = getaddrinfo(new_uri, NULL, &hints, &uri_res)) != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(status));
        return 1;
    }


    for (p = uri_res; p != NULL; p = p->ai_next) {
        void *addr;
        char ipstr[INET6_ADDRSTRLEN];

        // Get the pointer to the address itself,
        // different fields in IPv4 and IPv6:
        if (p->ai_family == AF_INET) { // IPv4
            struct sockaddr_in *ipv4 = (struct sockaddr_in *)p->ai_addr;
            addr = &(ipv4->sin_addr);
        } else { // IPv6
            struct sockaddr_in6 *ipv6 = (struct sockaddr_in6 *)p->ai_addr;
            addr = &(ipv6->sin6_addr);
        }

        // Convert the IP to a string
        inet_ntop(p->ai_family, addr, ipstr, sizeof(ipstr));

        // Check if this IP address matches any of the addresses associated with the local hostname
        for (int i = 0; i < num_addresses; i++) {
            if (p->ai_family == addresses[i].family && strcmp(ipstr, addresses[i].ipstr) == 0) {
                return FALSE;
            }
        }
    }

    freeaddrinfo(uri_res); // Free the linked list
    return TRUE;
}

gboolean cups_is_remote(cups_dest_t *dest)
{
    g_assert_nonnull(dest);
    const char *device_uri = cupsGetOption("device-uri", dest->num_options, dest->options);

    const char *uri = cfResolveURI(device_uri);

    fprintf(stderr, "XXX10: deviceURI: %s \n", device_uri);
    fprintf(stderr, "XXX11: cfURI: %s \n", uri);

    // Check for "localhost"
    if (strstr(uri, "localhost") != NULL) {
        return FALSE;
    }
    
    // Check for "::1"
    if (strstr(uri, "::1") != NULL) {
        return FALSE;
    }
    
    // Check for IPv4 IP addresses starting with "127"
    if (strncmp(uri, "127.", 4) == 0) {
        return FALSE;
    }

    // Check if the URI starts with "usb://" or "parallel://"
    if (strncmp(uri, "usb://", 6) == 0 || strncmp(uri, "parallel://", 11) == 0) {
        return FALSE;
    }

    return checkRemote(uri);
}

char *extract_ipp_attribute(ipp_attribute_t *attr, int index, const char *option_name)
{
    /** first deal with the totally unique cases **/
    if (strcmp(option_name, CUPS_ORIENTATION) == 0)
        return extract_orientation_from_ipp(attr, index);

    /** Then deal with the generic cases **/
    char *str;
    const char *attrstr;
    switch (ippGetValueTag(attr))
    {
    case IPP_TAG_INTEGER:
        #define TAG_INTEGER_LEN 50
        str = (char *)(malloc(sizeof(char) * TAG_INTEGER_LEN));
        if (str == NULL)
            return NULL;
        snprintf(str, TAG_INTEGER_LEN, "%d", ippGetInteger(attr, index));
        break;

    case IPP_TAG_ENUM:
        attrstr = ippEnumString(option_name, ippGetInteger(attr, index));
	str = strdup(attrstr);
        break;

    case IPP_TAG_BOOLEAN:
        return g_strdup(ippGetBoolean(attr, index) ? "true" : "false");

    case IPP_TAG_RANGE:
        #define TAG_RANGE_LEN 100
        str = (char *)(malloc(sizeof(char) * TAG_RANGE_LEN));
        if (str == NULL)
            return NULL;
        int upper, lower = ippGetRange(attr, index, &upper);
        snprintf(str, TAG_RANGE_LEN, "%d-%d", lower, upper);
        break;

    case IPP_TAG_RESOLUTION:
        return extract_res_from_ipp(attr, index);
    default:
        return extract_string_from_ipp(attr, index);
    }

    return str;
}

char *extract_res_from_ipp(ipp_attribute_t *attr, int index)
{
    int xres, yres;
    ipp_res_t units;
    xres = ippGetResolution(attr, index, &yres, &units);

    char *unit = units == IPP_RES_PER_INCH ? "dpi" : "dpcm";
    char buf[100];
    if (xres == yres)
        snprintf(buf, sizeof(buf), "%d%s", xres, unit);
    else
        snprintf(buf, sizeof(buf), "%dx%d%s", xres, yres, unit);

    return g_strdup(buf);
}

char *extract_string_from_ipp(ipp_attribute_t *attr, int index)
{
    return g_strdup(ippGetString(attr, index, NULL));
}

char *extract_orientation_from_ipp(ipp_attribute_t *attr, int index)
{
    char *str = g_strdup(ippEnumString(CUPS_ORIENTATION, ippGetInteger(attr, index)));
    if (strcmp("0", str) == 0)
        str = g_strdup("automatic-rotation");
    return str;
}

void print_job(cups_job_t *j)
{
    logdebug("title : %s\n", j->title);
    logdebug("dest : %s\n", j->dest);
    logdebug("job-id : %d\n", j->id);
    logdebug("user : %s\n", j->user);

    char *state = translate_job_state(j->state);
    logdebug("state : %s\n", state);
}

char *get_option_translation(PrinterCUPS *p,
                             const char *option_name,
                             const char *locale)
{
    char *copy;
    const char *uri, *translation;
    static const char *const req_attrs[] = {"printer-strings-uri"};
    ipp_attribute_t *attr;
    ipp_t *request, *response;
    cups_array_t *opts_catalog, *printer_opts_catalog;

    ensure_dest_info(p);

#if CUPS_VERSION_MAJOR < 3
    /* Vendor PPD options on driver-based queues: serve the localized
     * text from the (cached) PPD without any IPP round trips. The PPD
     * keyword is not known to the IPP translation catalogs. */
    {
        ppd_file_t *ppd = ensure_ppd(p);
        ppd_option_t *po = ppd ? ppdFindOption(ppd, option_name) : NULL;
        if (po && po->text[0])
            return g_strdup(po->text);
    }
#endif

    request = ippNewRequest(IPP_OP_GET_PRINTER_ATTRIBUTES);
    uri = cupsGetOption("printer-uri-supported", 
                        p->dest->num_options,
                        p->dest->options);
    ippAddString(request, IPP_TAG_OPERATION, IPP_TAG_URI,
                    "printer-uri", NULL, uri);
    ippAddStrings(request, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
                    "requested-attributes", 1, NULL, req_attrs);
    response = cupsDoRequest(CUPS_HTTP_DEFAULT, request, "/");    
	if (cupsLastError() >= IPP_STATUS_ERROR_BAD_REQUEST)
    {
        /* request failed */
        logerror("Request failed: %s\n", cupsLastErrorString());
        ippDelete(response);
        return g_strdup(option_name);
    }

    opts_catalog = cfCatalogOptionArrayNew();
    cfCatalogLoad(NULL, locale, opts_catalog);
    printer_opts_catalog = cfCatalogOptionArrayNew();
    if ((attr = ippFindAttribute(response, "printer-strings-uri",
                                    IPP_TAG_URI)) != NULL)
    {
        cfCatalogLoad(ippGetString(attr, 0, NULL), NULL, printer_opts_catalog);
    }

    translation = cfCatalogLookUpOption((char *)option_name, 
                                        opts_catalog, printer_opts_catalog);
    copy = g_strdup(translation);

#if CUPS_VERSION_MAJOR < 3
    /*
     * A merged option has an IPP name; when the IPP catalogs have no
     * translation for it, fall back to the text of the PPD option that
     * represents the same concept.
     */
    if (!copy)
    {
        ppd_option_t *po = ppd_option_for_ipp(ensure_ppd(p), option_name);
        if (po && po->text[0])
            copy = g_strdup(po->text);
    }
#endif

    cupsArrayDelete(opts_catalog);
    cupsArrayDelete(printer_opts_catalog);
    ippDelete(response);
    return copy;
}

char *get_choice_translation(PrinterCUPS *p,
                             const char *option_name,
                             const char *choice_name,
                             const char *locale)
{
    char *copy;
    const char *uri, *translation;
    static const char *const req_attrs[] = {"printer-strings-uri"};
    ipp_attribute_t *attr;
    ipp_t *request, *response;
    cups_array_t *opts_catalog, *printer_opts_catalog;

    ensure_dest_info(p);

#if CUPS_VERSION_MAJOR < 3
    /* Vendor PPD options on driver-based queues: serve the localized
     * text from the (cached) PPD without any IPP round trips. */
    {
        ppd_file_t *ppd = ensure_ppd(p);
        ppd_option_t *po = ppd ? ppdFindOption(ppd, option_name) : NULL;
        ppd_choice_t *pc = po ? ppdFindChoice(po, choice_name) : NULL;
        if (pc && pc->text[0])
            return g_strdup(pc->text);
    }
#endif

    request = ippNewRequest(IPP_OP_GET_PRINTER_ATTRIBUTES);
    uri = cupsGetOption("printer-uri-supported", 
                        p->dest->num_options,
                        p->dest->options);
    ippAddString(request, IPP_TAG_OPERATION, IPP_TAG_URI,
                    "printer-uri", NULL, uri);
    ippAddStrings(request, IPP_TAG_OPERATION, IPP_TAG_KEYWORD,
                    "requested-attributes", 1, NULL, req_attrs);
    response = cupsDoRequest(CUPS_HTTP_DEFAULT, request, "/");
    if (cupsLastError() >= IPP_STATUS_ERROR_BAD_REQUEST)
    {
        /* request failed */
        logerror("Request failed: %s\n", cupsLastErrorString());
        ippDelete(response);
        return g_strdup(choice_name);
    }

    opts_catalog = cfCatalogOptionArrayNew();
    cfCatalogLoad(NULL, locale, opts_catalog);
    printer_opts_catalog = cfCatalogOptionArrayNew();
    if ((attr = ippFindAttribute(response, "printer-strings-uri",
                                    IPP_TAG_URI)) != NULL)
    {
        cfCatalogLoad(ippGetString(attr, 0, NULL), NULL, printer_opts_catalog);
    }

    translation = cfCatalogLookUpChoice((char *)choice_name, (char *)option_name,
                                        opts_catalog, printer_opts_catalog);
    copy = g_strdup(translation);

#if CUPS_VERSION_MAJOR < 3
    /*
     * A merged option has an IPP name and IPP choice names; when the
     * IPP catalogs have no translation for a choice, fall back to the
     * text of the corresponding PPD choice.
     */
    if (!copy)
    {
        ppd_option_t *po = ppd_option_for_ipp(ensure_ppd(p), option_name);
        ppd_choice_t *pc = po ? ppd_choice_for_ipp(option_name, po,
                                                   choice_name) : NULL;
        if (pc && pc->text[0])
            copy = g_strdup(pc->text);
    }
#endif

    cupsArrayDelete(opts_catalog);
    cupsArrayDelete(printer_opts_catalog);
    ippDelete(response);
    return copy;
}

GVariant *get_printer_translations(PrinterCUPS *p, const char *locale)
{
    int num_opts;
    Option *opts;
    GVariant *translations;
    GVariantBuilder *builder;

    char *group;
    char *name_tr, *group_tr, *choice_tr;
    char *name_key, *group_key, *choice_key;

    num_opts = get_all_options(p, &opts);
    builder = g_variant_builder_new(G_VARIANT_TYPE(CPDB_TL_DICT_ARGS));
    for (int i = 0; i < num_opts; i++)
    {
        /* add translation for option name */
        name_tr = get_option_translation(p, opts[i].option_name, locale);
        name_key = cpdbConcatSep(CPDB_OPT_PREFIX, opts[i].option_name);
        if (name_tr)
        {
            logdebug("Translation '%s' : '%s'\n", name_key, name_tr);
            g_variant_builder_add(builder, CPDB_TL_ARGS, name_key, name_tr);
        }
        g_free(name_tr);

        /* add translation for option group */
        group = cpdbGetGroup(opts[i].option_name);
        group_key = cpdbConcatSep(CPDB_GRP_PREFIX, group);
        group_tr = cpdbGetGroupTranslation2(group, locale);
        if (group_tr)
        {
            logdebug("Translation '%s' : '%s'\n", group_key, group_tr);
            g_variant_builder_add(builder, CPDB_TL_ARGS, group_key, group_tr);
        }
        g_free(group);
        g_free(group_key);
        g_free(group_tr);

        /* add translation for option choices */
        for (int j = 0; j < opts[i].num_supported; j++)
        {
            choice_tr = get_choice_translation(p, opts[i].option_name, opts[i].supported_values[j], locale);
            choice_key = cpdbConcatSep(name_key, opts[i].supported_values[j]);
            if (choice_tr)
            {
                logdebug("Translation '%s' : '%s'\n", choice_key, choice_tr);
                g_variant_builder_add(builder, CPDB_TL_ARGS, choice_key, choice_tr);
            }
            g_free(choice_key);
            g_free(choice_tr);
        }

        g_free(name_key);
    }
    translations = g_variant_builder_end(builder);
    g_variant_builder_unref(builder);
    free_options(num_opts, opts);

    return translations;
}

char *translate_job_state(ipp_jstate_t state)
{
    switch (state)
    {
    case IPP_JSTATE_ABORTED:
        return CPDB_JOB_STATE_ABORTED;
    case IPP_JSTATE_CANCELED:
        return CPDB_JOB_STATE_CANCELLED;
    case IPP_JSTATE_HELD:
        return CPDB_JOB_STATE_HELD;
    case IPP_JSTATE_PENDING:
        return CPDB_JOB_STATE_PENDING;
    case IPP_JSTATE_PROCESSING:
        return CPDB_JOB_STATE_PRINTING;
    case IPP_JSTATE_STOPPED:
        return CPDB_JOB_STATE_STOPPED;
    case IPP_JSTATE_COMPLETED:
        return CPDB_JOB_STATE_COMPLETED;
    default:
        return "NA";
    }
}

GVariant *pack_cups_job(cups_job_t job)
{
    logdebug("%s\n", job.dest);
    GVariant **t = g_new0(GVariant *, 7);
    char jobid[20];
    snprintf(jobid, sizeof(jobid), "%d", job.id);
    t[0] = g_variant_new_string(jobid);
    t[1] = g_variant_new_string(job.title);
    t[2] = g_variant_new_string(job.dest);
    t[3] = g_variant_new_string(job.user);
    t[4] = g_variant_new_string(translate_job_state(job.state));
    t[5] = g_variant_new_string(cpdb_httpDateString(job.creation_time));
    t[6] = g_variant_new_int32(job.size);
    GVariant *tuple_variant = g_variant_new_tuple(t, 7);
    g_free(t);
    return tuple_variant;
}

void free_string(char *str)
{
    if (str)
    {
        free(str);
    }
}
