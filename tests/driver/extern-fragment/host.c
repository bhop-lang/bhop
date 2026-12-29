typedef struct { float a[128]; } Tile;
Tile relu(Tile t) {
    for (int i = 0; i < 128; i++) if (t.a[i] < 0) t.a[i] = 0;
    return t;
}
