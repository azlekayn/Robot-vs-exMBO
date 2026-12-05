// Deterministic regression for the disabled/unavailable Matching2 world path.
//
// Formerly the backend-disabled path returned ORBIS_OK with one manufactured world id 1.
// The guest treats that as a successful short list and indexes its fixed ten-world table by
// world_id - 1, reaching an empty entry (id 0) and throwing std::out_of_range at eboot
// 0x34B09C. The error path must stay an error with a correctly sized/zeroed list, never a
// fake successful world.
#include "../gpu/bbnet/shadps4/core/libraries/np/np_matching2/np_matching2_internal.h"
#include <cassert>
#include <cstdio>

using namespace Libraries::Np::NpMatching2;

int main() {
    CallbackPayload payload;
    void* data = FillEmptyWorldInfoListPayload(payload);
    assert(payload.world_info_response != nullptr);
    assert(payload.world_info_response->world == nullptr);
    assert(payload.world_info_response->worldNum == 0);
    assert(payload.world_list.empty());
    assert(data == payload.world_info_response.get());
    assert(payload.request_data == data);

    /* Re-filling a used payload must not keep a previous list or a previous request_data. */
    payload.world_list.resize(3);
    void* again = FillEmptyWorldInfoListPayload(payload);
    assert(payload.world_list.empty());
    assert(payload.world_info_response->world == nullptr);
    assert(payload.world_info_response->worldNum == 0);
    assert(again == payload.world_info_response.get());
    assert(payload.request_data == again);

    std::puts("matching2 empty world error payload: ok");
    return 0;
}
