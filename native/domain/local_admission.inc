BEGIN_MACHINE(ShellLocalAdmission)
 STATE(Open)
 STATE(Closed)
 EVENT(Close)
 EVENT(Replace)
 INIT(Open)
 ON(Open, Close, Closed)
 ON(Closed, Replace, Open)
END_MACHINE
