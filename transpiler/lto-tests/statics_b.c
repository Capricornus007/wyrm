static int counter = 200;
static int bump(int x) { return x + counter; }
int statics_b(int x) { counter += 2; return bump(x); }
