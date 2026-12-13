#include "media.h"
#include <iostream>

int main(int argc, char** argv) {
    int bad = 0;
    for (int i = 1; i < argc; i++) {
        try {
            layer::Image img(argv[i]);
            auto b = layer::inspect(img);
            std::cout << b.format << " " << b.detail << " size=" << img.size()
                      << " kernel=" << b.linuxImage.bytes << " initrd=" << b.initrd.bytes << "\n";
            if (b.diskLinux())
                std::cout << "Linux root partition " << b.rootPartition << "\n";
            if (!b.bootable())
                bad = 1;
        } catch (std::exception& ex) {
            std::cerr << ex.what() << "\n";
            bad = 2;
        }
    }
    return bad;
}
