// Full-protobuf corpus driver for the shadNet wire golden test.
//
// The shipping client/server use the lite runtime, which has no reflection. This host/CI tool
// loads shadnet.desc, builds one non-default instance of EVERY message by reflection, checks a
// serialize -> parse -> compare round trip and an empty UnknownFieldSet, and writes the raw bytes
// to a manifest. Lite builds can only round-trip the provided bytes; this tool owns generation
// and the semantic comparison.
//
// Build (inside the pinned dependency container):
//   g++ -std=c++20 -O2 tests/proto_golden.cpp -lprotobuf -pthread -o proto-golden
// Run:
//   proto-golden shadnet.desc outdir
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/descriptor.pb.h>
#include <google/protobuf/dynamic_message.h>
#include <google/protobuf/util/message_differencer.h>

namespace fs = std::filesystem;
using google::protobuf::Descriptor;
using google::protobuf::DescriptorPool;
using google::protobuf::DynamicMessageFactory;
using google::protobuf::FieldDescriptor;
using google::protobuf::FileDescriptorSet;
using google::protobuf::Message;
using google::protobuf::Reflection;

namespace {

constexpr int kMaxDepth = 4;

void SetScalar(const Reflection* r, Message* m, const FieldDescriptor* f, int index, int depth);

void SetMessage(const Reflection* r, Message* m, const FieldDescriptor* f, int index, int depth) {
    if (depth > kMaxDepth) return;
    Message* child = f->is_repeated() ? r->AddMessage(m, f) : r->MutableMessage(m, f, nullptr);
    if (!child) return;
    for (int i = 0; i < child->GetDescriptor()->field_count(); ++i) {
        SetScalar(child->GetReflection(), child, child->GetDescriptor()->field(i), -1, depth + 1);
    }
    (void)index;
}

void SetScalar(const Reflection* r, Message* m, const FieldDescriptor* f, int index, int depth) {
    const bool repeated = f->is_repeated();
    const auto set_int32 = [&](int32_t v) {
        if (repeated) r->AddInt32(m, f, v); else r->SetInt32(m, f, v);
    };
    const auto set_int64 = [&](int64_t v) {
        if (repeated) r->AddInt64(m, f, v); else r->SetInt64(m, f, v);
    };
    const auto set_uint32 = [&](uint32_t v) {
        if (repeated) r->AddUInt32(m, f, v); else r->SetUInt32(m, f, v);
    };
    const auto set_uint64 = [&](uint64_t v) {
        if (repeated) r->AddUInt64(m, f, v); else r->SetUInt64(m, f, v);
    };
    switch (f->cpp_type()) {
    case FieldDescriptor::CPPTYPE_INT32: set_int32(-7); break;
    case FieldDescriptor::CPPTYPE_INT64: set_int64(-9); break;
    case FieldDescriptor::CPPTYPE_UINT32: set_uint32(0xFFFFFFFFu); break;
    case FieldDescriptor::CPPTYPE_UINT64: set_uint64(0xFFFFFFFFFFFFFFFFull); break;
    case FieldDescriptor::CPPTYPE_DOUBLE:
        if (repeated) r->AddDouble(m, f, 1.25); else r->SetDouble(m, f, 1.25);
        break;
    case FieldDescriptor::CPPTYPE_FLOAT:
        if (repeated) r->AddFloat(m, f, 1.5f); else r->SetFloat(m, f, 1.5f);
        break;
    case FieldDescriptor::CPPTYPE_BOOL:
        if (repeated) r->AddBool(m, f, true); else r->SetBool(m, f, true);
        break;
    case FieldDescriptor::CPPTYPE_ENUM: {
        const auto* e = f->enum_type();
        const auto* value = e->value(0);
        for (int i = 1; i < e->value_count(); ++i) {
            if (e->value(i)->number() != 0) { value = e->value(i); break; }
        }
        if (repeated) r->AddEnum(m, f, value); else r->SetEnum(m, f, value);
        break;
    }
    case FieldDescriptor::CPPTYPE_STRING: {
        std::string s = f->type() == FieldDescriptor::TYPE_BYTES
                            ? std::string("\0\xff", 2)
                            : std::string("x");
        if (repeated) r->AddString(m, f, s); else r->SetString(m, f, s);
        break;
    }
    case FieldDescriptor::CPPTYPE_MESSAGE:
        if (repeated) {
            SetMessage(r, m, f, index, depth);
        } else {
            SetMessage(r, m, f, index, depth);
        }
        break;
    }
}

bool BuildAndCheck(const Descriptor* d, DynamicMessageFactory* factory,
                   const fs::path& outdir, int ordinal) {
    const std::string full_name(d->full_name());
    std::unique_ptr<Message> msg(factory->GetPrototype(d)->New());
    for (int i = 0; i < d->field_count(); ++i) {
        const FieldDescriptor* f = d->field(i);
        SetScalar(msg->GetReflection(), msg.get(), f, -1, 0);
        if (f->is_repeated()) {
            // Two elements make a repeated field's encoding visible; avoid recursive explosion.
            SetScalar(msg->GetReflection(), msg.get(), f, 1, 1);
        }
    }
    const std::string bytes = msg->SerializeAsString();
    std::unique_ptr<Message> parsed(factory->GetPrototype(d)->New());
    if (!parsed->ParseFromString(bytes)) {
        std::fprintf(stderr, "parse failed: %s\n", full_name.c_str());
        return false;
    }
    if (!google::protobuf::util::MessageDifferencer::Equals(*msg, *parsed)) {
        std::fprintf(stderr, "semantic mismatch: %s\n", full_name.c_str());
        return false;
    }
    if (!parsed->GetReflection()->GetUnknownFields(*parsed).empty()) {
        std::fprintf(stderr, "unknown fields after parse: %s\n", full_name.c_str());
        return false;
    }
    // proto3 default/presence case: an entirely empty message must also round-trip.
    std::unique_ptr<Message> empty(factory->GetPrototype(d)->New());
    const std::string empty_bytes = empty->SerializeAsString();
    std::unique_ptr<Message> empty_parsed(factory->GetPrototype(d)->New());
    if (!empty_parsed->ParseFromString(empty_bytes) ||
        !google::protobuf::util::MessageDifferencer::Equals(*empty, *empty_parsed)) {
        std::fprintf(stderr, "empty round-trip failed: %s\n", full_name.c_str());
        return false;
    }
    // Write the canonical parsed form so the lite driver can require byte-identical output.
    const std::string canonical = parsed->SerializeAsString();
    const std::string name = std::to_string(ordinal) + "_" + full_name + ".bin";
    std::ofstream out(outdir / name, std::ios::binary);
    out.write(canonical.data(), static_cast<std::streamsize>(canonical.size()));
    if (!out) {
        std::fprintf(stderr, "write failed: %s\n", name.c_str());
        return false;
    }
    std::printf("%s\t%zu\t%s\n", full_name.c_str(), canonical.size(), name.c_str());
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s <shadnet.desc> <outdir>\n", argv[0]);
        return 2;
    }
    FileDescriptorSet set;
    std::ifstream in(argv[1], std::ios::binary);
    if (!in || !set.ParseFromIstream(&in)) {
        std::fprintf(stderr, "cannot read descriptor set: %s\n", argv[1]);
        return 2;
    }
    DescriptorPool pool;
    for (const auto& file : set.file()) {
        if (!pool.BuildFile(file)) {
            std::fprintf(stderr, "cannot load descriptor: %s\n", file.name().c_str());
            return 2;
        }
    }
    const auto* file = pool.FindFileByName("shadnet.proto");
    if (!file) {
        std::fprintf(stderr, "shadnet.proto not in descriptor set\n");
        return 2;
    }
    fs::create_directories(fs::path(argv[2]));
    DynamicMessageFactory factory(&pool);
    int ordinal = 0;
    for (int i = 0; i < file->message_type_count(); ++i) {
        if (!BuildAndCheck(file->message_type(i), &factory, argv[2], ordinal++)) return 1;
    }
    std::printf("messages\t%d\n", ordinal);
    return 0;
}
