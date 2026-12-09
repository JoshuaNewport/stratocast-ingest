#include "LevelIII_Types.h"
#include "leveliii/ProductDatabase.h"

namespace leveliii {

const char* GetProductName(int16_t code) {
    return ProductDatabase::Instance().GetProductName(code);
}

const char* GetProductCategory(int16_t code) {
    return ProductDatabase::Instance().GetProductCategory(code);
}

const char* GetProductStorageCategory(int16_t code) {
    return ProductDatabase::Instance().GetProductStorageCategory(code);
}

bool IsFeatureProduct(int16_t code) {
    switch (code) {
        case 58: // STI - Storm Tracking Information
        case 59: // HI - Hail Index
        case 61: // TVS - Tornado Vortex Signature
        case 143: // TRU - TVS Rapid Update
            return true;
        default:
            return false;
    }
}

} // namespace leveliii
