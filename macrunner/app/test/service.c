// The hidden helper's interface, from the app's side of it (service.sh). Each line says what the service
// answered to one message.
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <xpc/xpc.h>

static dispatch_semaphore_t ended;

static xpc_connection_t connect_to_service(void)
{
    xpc_connection_t c = xpc_connection_create("org.thylacine.mac.vmm", NULL);
    xpc_connection_set_event_handler(c, ^(xpc_object_t event) {
        if (event == XPC_ERROR_CONNECTION_INTERRUPTED) {
            dispatch_semaphore_signal(ended);
        }
    });
    xpc_connection_activate(c);
    return c;
}

// What the service answers, or that it does not in a second.
static void tell(const char *what, xpc_connection_t c, xpc_object_t message)
{
    dispatch_semaphore_t answered = dispatch_semaphore_create(0);
    __block struct { char text[200]; } said = {"no answer"};

    xpc_connection_send_message_with_reply(c, message, NULL, ^(xpc_object_t reply) {
        const char *why = xpc_get_type(reply) == XPC_TYPE_DICTIONARY
            ? xpc_dictionary_get_string(reply, "error") : "the connection ended";
        snprintf(said.text, sizeof(said.text), "%s", why ? why : "taken");
        dispatch_semaphore_signal(answered);
    });
    dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC));
    printf("%s: %s\n", what, said.text);
    fflush(stdout);
}

static xpc_object_t start(const char *const *args, size_t n)
{
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    xpc_object_t argv = xpc_array_create(NULL, 0);
    for (size_t i = 0; i < n; i++) {
        xpc_array_set_string(argv, XPC_ARRAY_APPEND, args[i]);
    }
    xpc_dictionary_set_value(message, "argv", argv);
    return message;
}

int main(void)
{
    ended = dispatch_semaphore_create(0);
    xpc_connection_t c = connect_to_service();
    xpc_object_t empty = xpc_dictionary_create(NULL, NULL, 0);
    xpc_object_t wait = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_bool(wait, "wait", true);

    tell("wait before a machine", c, wait);
    tell("no arguments", c, empty);

    xpc_object_t number = xpc_dictionary_create(NULL, NULL, 0);
    xpc_object_t one = xpc_array_create(NULL, 0);
    xpc_array_set_int64(one, XPC_ARRAY_APPEND, 1);
    xpc_dictionary_set_value(number, "argv", one);
    tell("an argument that is a number", c, number);

    const char *hole[] = {"-serial", "chardev:@fd:console@"};
    tell("a hole", c, start(hole, 2));

    xpc_object_t text = start(hole, 2);
    xpc_object_t fds = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(fds, "console", "1");
    xpc_dictionary_set_value(text, "fds", fds);
    tell("a descriptor that is text", c, text);

    // None of these was a start: a machine can be started here still.
    const char *machine[] = {"-machine", "none", "-nodefaults", "-no-user-config", "-display", "none", "-S"};
    xpc_object_t real = start(machine, sizeof(machine) / sizeof(*machine));
    xpc_dictionary_set_fd(real, "log", STDERR_FILENO);
    tell("a machine", c, real);
    tell("a second one", c, real);

    xpc_connection_t other = connect_to_service();
    tell("a second one, on another connection", other, real);
    tell("wait on another connection", other, wait);
    tell("wait", c, wait);

    // The machine is this connection's, and goes with it. The other one sees the process end.
    xpc_connection_cancel(c);
    long late = dispatch_semaphore_wait(ended, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    printf("the connection is let go of: the process %s\n", late ? "is still there" : "ends");
    return 0;
}
