#pragma once

namespace hyprworks::printing {

struct Printer {
    char name[256]{}, description[256]{}, location[256]{};
    unsigned char default_printer = 0;
};

}
