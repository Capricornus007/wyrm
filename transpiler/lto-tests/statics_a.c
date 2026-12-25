static int counter = 10;
static int bump(int x) { return x + counter; }
int statics_a(int x) { counter += 1; return bump(x); }
