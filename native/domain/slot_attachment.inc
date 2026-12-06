BEGIN_MACHINE(ShellSlotAttachment)
 STATE(Attached)
 STATE(Detached)
 EVENT(Detach)
 INIT(Attached)
 TERMINAL(Detached)
 ON(Attached, Detach, Detached)
END_MACHINE
