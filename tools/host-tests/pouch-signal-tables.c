// Every signal that has a note, taken around Pouch's tables. tools/test-pouch-signal-tables.py
// puts this behind the tables' own functions, cut out of the patched musl.
int main(void)
{
    int bad = 0;
    for (int sig = 1; sig < 32; sig++) {
        const char *name = 0;
        if (__pouch_sig_to_note(sig, &name) != 0) continue;
        printf("note %s\n", name);
        if (__pouch_note_to_sig(name) != sig) { printf("BAD %s: the note names signal %d, not %d\n", name, __pouch_note_to_sig(name), sig); bad = 1; }
        if (sig == SIGKILL) continue;    /* neither masked nor waited for */
        sigset_t one, out;
        sigemptyset(&one);
        sigaddset(&one, sig);
        __pouch_note_to_sigset(__pouch_sigset_to_note(&one), &out);
        if (sigismember(&out, sig) != 1) { printf("BAD %s: lost through the mask\n", name); bad = 1; }
        __pouch_take_to_sigset(__pouch_sigset_to_take(&one), &out);
        for (int o = 1; o < 32; o++)
            if ((sigismember(&out, o) == 1) != (o == sig)) { printf("BAD %s: the take word turns signal %d\n", name, o); bad = 1; }
    }
    return bad;
}
