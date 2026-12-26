#pragma once
#include "coop/element/element.h"
namespace coop::element {
struct Registry {
    static Registry& Get() { static Registry instance; return instance; }
    ElementId EidForActor(void*) const { return kInvalidId; }
};
}
