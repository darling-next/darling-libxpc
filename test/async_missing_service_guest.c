/* Real guest IPC lifecycle regression: absent-service invalidation, deferred reply
 * lifetime, and a connected anonymous endpoint across suspension. */
#include <dispatch/dispatch.h>
#include <xpc/xpc.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static int failures;
static int check(int condition, const char *name)
{
    printf("XPC_ASYNC_CHECK=%s %s\n", condition ? "PASS" : "FAIL", name);
    if (!condition) ++failures;
    return condition;
}

static int completed(dispatch_semaphore_t semaphore)
{
    return dispatch_semaphore_wait(semaphore,
        dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0;
}

typedef struct {
    dispatch_semaphore_t replies, invalidation;
    atomic_int reply_count, event_count, wrong_error, wrong_queue;
    char marker;
} MissingState;
static MissingState missing[3];

static void send_missing(xpc_connection_t connection, dispatch_queue_t queue, MissingState *state)
{
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(request, "operation", "absence-lifecycle");
    xpc_connection_send_message_with_reply(connection, request, queue, ^(xpc_object_t reply) {
        if (reply != XPC_ERROR_CONNECTION_INVALID) atomic_fetch_add(&state->wrong_error, 1);
        if (dispatch_get_specific(&state->marker) != state) atomic_fetch_add(&state->wrong_queue, 1);
        atomic_fetch_add(&state->reply_count, 1);
        dispatch_semaphore_signal(state->replies);
    });
    xpc_release(request);
}

static void absent_service(int before_activation)
{
    MissingState *state = &missing[before_activation];
    dispatch_queue_t queue = dispatch_queue_create("xpc-absence-consumer", NULL);
    dispatch_queue_set_specific(queue, &state->marker, state, NULL);
    state->replies = dispatch_semaphore_create(0);
    state->invalidation = dispatch_semaphore_create(0);
    char name[128];
    snprintf(name, sizeof(name), "org.darlinghq.libxpc.tests.absent.%ld.%d", (long)getpid(), before_activation);
    xpc_connection_t connection = xpc_connection_create_mach_service(name, queue, 0);
    xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
        if (event != XPC_ERROR_CONNECTION_INVALID) atomic_fetch_add(&state->wrong_error, 1);
        if (dispatch_get_specific(&state->marker) != state) atomic_fetch_add(&state->wrong_queue, 1);
        atomic_fetch_add(&state->event_count, 1);
        dispatch_semaphore_signal(state->invalidation);
    });
    if (before_activation) send_missing(connection, queue, state);
    xpc_connection_activate(connection);
    if (!before_activation) send_missing(connection, queue, state);
    int reply = completed(state->replies);
    int event = completed(state->invalidation);
    check(reply && event, before_activation ? "queued-before-activation-fails-with-callbacks" : "send-after-failed-activation-fails-with-callbacks");
    if (reply && event) {
        send_missing(connection, queue, state);
        check(completed(state->replies), "post-terminal-request-is-not-parked");
        dispatch_sync(queue, ^{});
        check(atomic_load(&state->reply_count) == 2 && atomic_load(&state->event_count) == 1,
            "two-replies-one-terminal-event");
        check(atomic_load(&state->wrong_error) == 0 && atomic_load(&state->wrong_queue) == 0,
            "terminal-invalid-errors-run-on-requested-queue");
    }
    xpc_connection_cancel(connection);
    xpc_release(connection);
    dispatch_release(queue);
}

static xpc_connection_t peer;
static dispatch_semaphore_t healthy_reply;
static atomic_int requests_received, reply_value;

static void send_healthy(xpc_connection_t connection, dispatch_queue_t queue)
{
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);
    xpc_connection_send_message_with_reply(connection, request, queue, ^(xpc_object_t reply) {
        atomic_store(&reply_value, xpc_get_type(reply) == XPC_TYPE_DICTIONARY ?
            (int)xpc_dictionary_get_int64(reply, "requests-received") : -1);
        dispatch_semaphore_signal(healthy_reply);
    });
    xpc_release(request);
}

static void connected_endpoint(void)
{
    dispatch_queue_t queue = dispatch_queue_create("xpc-healthy-consumer", NULL);
    healthy_reply = dispatch_semaphore_create(0);
    xpc_connection_t listener = xpc_connection_create(NULL, queue);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t event) {
        if (xpc_get_type(event) != XPC_TYPE_CONNECTION) return;
        peer = (xpc_connection_t)xpc_retain(event);
        xpc_connection_t accepted = peer;
        xpc_connection_set_event_handler(accepted, ^(xpc_object_t request) {
            if (xpc_get_type(request) != XPC_TYPE_DICTIONARY) return;
            int count = atomic_fetch_add(&requests_received, 1) + 1;
            xpc_object_t response = xpc_dictionary_create_reply(request);
            xpc_dictionary_set_int64(response, "requests-received", count);
            xpc_connection_send_message(accepted, response);
            xpc_release(response);
        });
        xpc_connection_activate(accepted);
    });
    xpc_connection_activate(listener);
    xpc_endpoint_t endpoint = xpc_endpoint_create(listener);
    xpc_connection_t connection = xpc_connection_create_from_endpoint(endpoint);
    xpc_connection_set_target_queue(connection, queue);
    xpc_connection_set_event_handler(connection, ^(xpc_object_t event) { (void)event; });
    xpc_release(endpoint);
    send_healthy(connection, queue);
    xpc_connection_activate(connection);
    int first = completed(healthy_reply);
    check(first && atomic_load(&reply_value) == 1 && atomic_load(&requests_received) == 1,
        "real-endpoint-queued-request-completes");
    if (first) {
        xpc_connection_suspend(connection);
        send_healthy(connection, queue);
        xpc_connection_resume(connection);
        check(completed(healthy_reply) && atomic_load(&reply_value) == 2 && atomic_load(&requests_received) == 2,
            "connected-request-survives-suspend-resume");
    }
    xpc_connection_cancel(connection);
    if (peer) xpc_connection_cancel(peer);
    xpc_connection_cancel(listener);
    xpc_release(connection);
    if (peer) xpc_release(peer);
    xpc_release(listener);
    dispatch_release(queue);
}

static void deferred_reply_lifetime(void)
{
    MissingState *state = &missing[2];
    dispatch_queue_t events = dispatch_queue_create("xpc-lifetime-events", NULL);
    dispatch_queue_t replies = dispatch_queue_create("xpc-lifetime-replies", NULL);
    dispatch_queue_set_specific(replies, &state->marker, state, NULL);
    dispatch_suspend(replies);
    state->replies = dispatch_semaphore_create(0);
    state->invalidation = dispatch_semaphore_create(0);
    char name[128];
    snprintf(name, sizeof(name), "org.darlinghq.libxpc.tests.absent.%ld.lifetime", (long)getpid());
    xpc_connection_t connection = xpc_connection_create_mach_service(name, events, 0);
    xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
        if (event != XPC_ERROR_CONNECTION_INVALID) atomic_fetch_add(&state->wrong_error, 1);
        atomic_fetch_add(&state->event_count, 1);
        dispatch_semaphore_signal(state->invalidation);
    });
    send_missing(connection, replies, state);
    send_missing(connection, replies, state);
    xpc_connection_activate(connection);
    int invalidated = completed(state->invalidation);
    check(invalidated, "terminal-event-does-not-wait-for-suspended-reply-queue");
    if (!invalidated) xpc_connection_cancel(connection);
    xpc_release(connection);
    dispatch_resume(replies);
    int first = completed(state->replies);
    int second = completed(state->replies);
    check(first && second && atomic_load(&state->reply_count) == 2 &&
        atomic_load(&state->event_count) == 1 && atomic_load(&state->wrong_error) == 0 &&
        atomic_load(&state->wrong_queue) == 0, "deferred-replies-outlive-caller-connection-reference");
    dispatch_release(replies);
    dispatch_release(events);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    absent_service(0);
    absent_service(1);
    deferred_reply_lifetime();
    connected_endpoint();
    printf("XPC_ASYNC_FAILURES=%d\n", failures);
    if (!failures) puts("XPC_ASYNC_SMOKE=PASS");
    return failures ? 1 : 0;
}
