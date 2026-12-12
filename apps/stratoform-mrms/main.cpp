// stratoform-mrms - MRMS -> RDA pseudo-station daemon. The implementation
// lives in mrms/ (sci::mrms).
#include "sci/mrms/MrmsProcessor.h"

int main(int argc, char** argv) {
    return sci::mrms::run(argc, argv);
}
