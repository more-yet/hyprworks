#pragma once

namespace hyprworks::printing {

struct Property {
    char value[1024]{};
    unsigned char present = 0;
};

struct Printer {
    char name[256]{};
    Property description, location, state, accepting;
    unsigned char default_printer = 0;
};

struct Job {
    char printer[256]{}, title[1024]{};
    int id = 0, state = 0, size_kib = 0;
};

}
