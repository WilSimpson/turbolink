#!/usr/bin/env python3
"""
Post-processes the code protoc-gen-turbolink generates, so it fits the TurboLink runtime of this
project. generate_protos.ps1 runs it on the freshly generated tree before comparing (-Verify) or
installing it; it is idempotent, so running it twice changes nothing.

Why a post-processor: the generator is an external tool (protoc-gen-turbolink, built from its own
repository). Every change below is also filed as a generator change in
Docs/api/codegen-pipeline.md; once the generator emits it, the matching step here becomes a no-op.

What it does (Docs/api/ADR-001-grpc-threading.md, ADR-002-generated-code-layout.md):
  1. *Context.cpp
     - unary calls: no ReadInitialMetadata round trip (StartUnaryCall()),
     - responses are converted on the completion thread into a shared USTRUCT and posted to the
       game thread (PostResponse), where the native handler and the dynamic delegate get them,
     - write-complete events are posted to the game thread (PostClientEvent),
     - client/bidi stream sends go through the bounded queue (SendOrQueue).
  2. *Client.cpp: the call is started under the context's CallLock (the completion thread handles
     its events concurrently).
  3. *Service.h/.cpp, *Service_Private.h/.cpp: the Call<Method>(Request, Lambda) API stores a native
     handler on the call's context instead of rooting a UObject wrapper bound to a shared multicast
     delegate, and returns the call's handle (cancel with the client's TryCancel). Connect() copes
     with a refused channel.
  4. *Marshaling.cpp: proto enum values are mapped with TurboLinkEnumCast (unknown -> 0, the
     _UNSPECIFIED value) instead of an unchecked cast into a uint8 UENUM. An optional message field is
     a TSharedPtr: it is sent only when it is set, and stays null when it was not received. A
     conversion left without that guard is a problem, and the run fails. Every other `optional` field
     gets a flag beside it, bHas<Field> (*Message.h): it says whether the field was received, and
     without it the field is not sent. A message field without `optional` is a plain struct and the
     generator sends it always; here an empty one is not sent (but money is: no coins are an amount). Where empty means something else than
     unset, in the *Request messages, the flag bHas<Field> sends it anyway.
  5. Emits Private/SMmoApiManifest/TurboLinkMethodTable.cpp (every method with its kind and
     audience; drives retry service configs and the audience policy) and
     Private/SMmoApiManifest/api_manifest.json (per-file audience, for the per-audience module
     layout, see --split-modules in ADR-002).
  6. --unity: groups the wrapper .cpp files of each generated directory into one translation unit
     (Private/<Dir>/<Dir>.Unity.cpp; the grouped files are renamed to .inl). protobuf's own .pb.cc
     files are never grouped.

Usage:
  postprocess_generated.py <TurboLinkGrpc module root> [--unity] [--check]
    --check   report what would change, change nothing, exit 1 if anything would.
"""

import argparse
import json
import os
import re
import sys

MARKER = "// [mmo-postprocess v1]"


def read(path):
    with open(path, "r", encoding="utf-8", errors="surrogateescape", newline="") as f:
        return f.read()


class Writer:
    def __init__(self, check):
        self.check = check
        self.changed = []

    def write(self, path, text):
        old = read(path) if os.path.exists(path) else None
        if old == text:
            return
        self.changed.append(path)
        if not self.check:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
                f.write(text)

    def rename(self, src, dst):
        self.changed.append(src + " -> " + dst)
        if not self.check:
            if os.path.exists(dst):
                os.remove(dst)
            os.rename(src, dst)


def nl_of(text):
    return "\r\n" if "\r\n" in text else "\n"


# --------------------------------------------------------------------------------------------
# 1. Context.cpp
# --------------------------------------------------------------------------------------------

RESPONSE_LAMBDA = re.compile(
    r"(?P<indent>[ \t]*)\[this\]\(const FGrpcResult& _Result, (?P<grpctype>[^*]+)\* _RpcResponse\)[ \t]*\r?\n"
    r"[ \t]*\{\r?\n"
    r"[ \t]*(?P<client>U\w+)\* client = \(U\w+\*\)\(this->Client\);\r?\n"
    r"[ \t]*if \(!\(client->(?P<delegate>\w+)\.IsBound\(\)\)\) return;\r?\n"
    r"\s*?\r?\n"
    r"[ \t]*(?P<ustruct>F\w+) response;\r?\n"
    r"[ \t]*if \(_RpcResponse\) \{\r?\n"
    r"[ \t]*GRPC_TO_TURBOLINK\(_RpcResponse, &response\);\r?\n"
    r"[ \t]*\}\r?\n"
    r"[ \t]*client->(?P=delegate)\.Broadcast\(Handle, _Result, response\);\r?\n"
    r"[ \t]*\}"
)

WRITE_COMPLETE_LAMBDA = re.compile(
    r"(?P<indent>[ \t]*), \[this\]\(\)[ \t]*\r?\n"
    r"[ \t]*\{\r?\n"
    r"[ \t]*(?P<client>U\w+)\* client = \(U\w+\*\)\(this->Client\);\r?\n"
    r"[ \t]*if \(!\(client->(?P<delegate>\w+)\.IsBound\(\)\)\) return;\r?\n"
    r"\s*?\r?\n"
    r"[ \t]*client->(?P=delegate)\.Broadcast\(Handle\);\r?\n"
    r"[ \t]*\}"
)

SEND_BLOCK = re.compile(
    r"(?P<indent>[ \t]*)if \(bCanSend\) \{\r?\n"
    r"[ \t]*RpcReaderWriter->Write\(rpcRequest, WriteTag\);\r?\n"
    r"[ \t]*bCanSend = false;\r?\n"
    r"[ \t]*\}\r?\n"
    r"[ \t]*else \{\r?\n"
    r"[ \t]*SendQueue\.push_back\(rpcRequest\);\r?\n"
    r"[ \t]*\}"
)


def transform_context_cpp(text):
    nl = nl_of(text)

    def response(m):
        i = m.group("indent")
        c, d, u = m.group("client"), m.group("delegate"), m.group("ustruct")
        return (
            f"{i}[this](const FGrpcResult& _Result, {m.group('grpctype')}* _RpcResponse){nl}"
            f"{i}{{{nl}"
            f"{i}\t// Completion thread: convert here, deliver on the game thread.{nl}"
            f"{i}\tTSharedRef<{u}, ESPMode::ThreadSafe> response = MakeShared<{u}, ESPMode::ThreadSafe>();{nl}"
            f"{i}\tif (_RpcResponse) {{{nl}"
            f"{i}\t\tGRPC_TO_TURBOLINK(_RpcResponse, &response.Get());{nl}"
            f"{i}\t}}{nl}"
            f"{i}\tPostResponse<{c}>(_Result, response,{nl}"
            f"{i}\t\t[]({c}* client, FGrpcContextHandle handle, const FGrpcResult& result, const {u}& message){nl}"
            f"{i}\t\t{{{nl}"
            f"{i}\t\t\tclient->{d}.Broadcast(handle, result, message);{nl}"
            f"{i}\t\t}});{nl}"
            f"{i}}}"
        )

    def write_complete(m):
        i = m.group("indent")
        c, d = m.group("client"), m.group("delegate")
        return (
            f"{i}, [this](){nl}"
            f"{i}{{{nl}"
            f"{i}\tPostClientEvent<{c}>([]({c}* client, FGrpcContextHandle handle){nl}"
            f"{i}\t{{{nl}"
            f"{i}\t\tclient->{d}.Broadcast(handle);{nl}"
            f"{i}\t}});{nl}"
            f"{i}}}"
        )

    text = RESPONSE_LAMBDA.sub(response, text)
    text = WRITE_COMPLETE_LAMBDA.sub(write_complete, text)
    text = SEND_BLOCK.sub(lambda m: f"{m.group('indent')}SendOrQueue(rpcRequest);", text)
    text = text.replace("RpcReaderWriter->ReadInitialMetadata(InitialTag);", "StartUnaryCall();")

    leftovers = [p for p in ("IsBound()", "ReadInitialMetadata", "SendQueue.push_back", "(this->Client)") if p in text]
    return text, leftovers


# --------------------------------------------------------------------------------------------
# 2. Client.cpp
# --------------------------------------------------------------------------------------------

CLIENT_CAST = re.compile(
    r"(?P<indent>[ \t]*)auto (?P<var>context\w+) = StaticCastSharedPtr<\w+>\(\*context\);(?P<nl>\r?\n)(?![ \t]*FScopeLock)"
)


def transform_client_cpp(text):
    def lock(m):
        i, v, nl = m.group("indent"), m.group("var"), m.group("nl")
        return f"{m.group(0)}{i}FScopeLock {v}Lock(&({v}->CallLock));{nl}"

    return CLIENT_CAST.sub(lock, text)


# --------------------------------------------------------------------------------------------
# 3. Service.h / Service.cpp / Service_Private.h / Service_Private.cpp
# --------------------------------------------------------------------------------------------

SERVICE_H_CALL = re.compile(r"(\n[ \t]*)void (Call\w+\(const F\w+& Request, F\w+ResponseLambda ResponseLambda)")
LAMBDA_TYPEDEF = re.compile(
    r"typedef TFunction<void\(const FGrpcResult& GrpcResult, const (?P<ustruct>F\w+)& Response\)> F(?P<method>\w+)ResponseLambda;"
)


def transform_service_h(text):
    nl = nl_of(text)
    text = SERVICE_H_CALL.sub(r"\1FGrpcContextHandle \2", text)
    note = (
        "\t// Call<Method>(Request, Lambda): the lambda runs on the game thread exactly once (response,"
        + nl + "\t// error, or CANCELLED on cancel/shutdown). Returns the call's handle; cancel it with"
        + nl + "\t// MakeClient()/the inner client's TryCancel. No UObject is created or rooted per call." + nl
    )
    if "No UObject is created or rooted per call." not in text:
        text = text.replace("public:" + nl + "\ttypedef TFunction<void(const FGrpcResult& GrpcResult",
                            "public:" + nl + note + "\ttypedef TFunction<void(const FGrpcResult& GrpcResult", 1)
    lambdas = {m.group("method"): m.group("ustruct") for m in LAMBDA_TYPEDEF.finditer(text)}
    return text, lambdas


SERVICE_CPP_CALL = re.compile(
    r"void (?P<svc>U\w+)::Call(?P<method>\w+)\((?P<params>const F\w+& Request, F\w+ResponseLambda ResponseLambda, (?P<finishparam>F\w+FinishLambda FinishLambda, )?FGrpcMetaData MetaData, float DeadLineSeconds)\)(?P<nl>\r?\n)"
    r"\{\r?\n"
    r"[ \t]*if \(InnerClient == nullptr\)\r?\n"
    r"[ \t]*\{\r?\n"
    r"[ \t]*InnerClient = MakeClient\(\);\r?\n"
    r"[ \t]*\}\r?\n"
    r"[ \t]*U\w+LambdaWrapper\* lambdaWrapper = NewObject<U\w+LambdaWrapper>\(\);\r?\n"
    r"[ \t]*lambdaWrapper->InnerClient = InnerClient;\r?\n"
    r"[ \t]*lambdaWrapper->ResponseLambda = ResponseLambda;\r?\n"
    r"(?:[ \t]*lambdaWrapper->FinishLambda = FinishLambda;\r?\n)?"
    r"[ \t]*lambdaWrapper->Handle = InnerClient->Init(?P=method)\(\);\r?\n"
    r"[ \t]*lambdaWrapper->AddToRoot\(\);\r?\n"
    r"[ \t]*InnerClient->On(?P=method)Response\.AddUniqueDynamic\(lambdaWrapper, &U\w+LambdaWrapper::OnResponse\);\r?\n"
    r"(?:[ \t]*InnerClient->OnContextStateChange\.AddDynamic\(lambdaWrapper, &U\w+LambdaWrapper::OnContextStateChanged\);\r?\n)?"
    r"[ \t]*InnerClient->(?P=method)\(lambdaWrapper->Handle, Request, MetaData, DeadLineSeconds\);\r?\n"
    r"\}"
)

CONNECT_CHANNEL = re.compile(
    r"(?P<indent>[ \t]*)if \(d->Channel == nullptr\) \{\r?\n"
    r"[ \t]*d->Channel = TurboLinkManager->d->CreateServiceChannel\([^\n]*\);\r?\n"
    r"[ \t]*\}(?P<nl>\r?\n)(?![ \t]*if \(d->Channel == nullptr\) \{\r?\n[ \t]*// refused)"
)


def transform_service_cpp(text, lambdas):
    def call(m):
        nl = m.group("nl")
        method = m.group("method")
        ustruct = lambdas.get(method)
        if ustruct is None:
            raise RuntimeError(f"no ResponseLambda typedef for {method}")
        return (
            f"FGrpcContextHandle {m.group('svc')}::Call{method}({m.group('params')}){nl}"
            f"{{{nl}"
            f"\tif (InnerClient == nullptr){nl}"
            f"\t{{{nl}"
            f"\t\tInnerClient = MakeClient();{nl}"
            f"\t}}{nl}"
            f"\tconst FGrpcContextHandle handle = InnerClient->Init{method}();{nl}"
            f"\tInnerClient->SetNativeResponseHandler(handle,{nl}"
            f"\t\t[ResponseLambda = MoveTemp(ResponseLambda)](const FGrpcResult& GrpcResult, const void* Response){nl}"
            f"\t\t{{{nl}"
            f"\t\t\tif (ResponseLambda){nl}"
            f"\t\t\t{{{nl}"
            f"\t\t\t\tResponseLambda(GrpcResult, *static_cast<const {ustruct}*>(Response));{nl}"
            f"\t\t\t}}{nl}"
            f"\t\t}});{nl}"
            + (
                f"\tInnerClient->SetNativeFinishHandler(handle, MoveTemp(FinishLambda));{nl}"
                if m.group("finishparam") else ""
            )
            + f"\tInnerClient->{method}(handle, Request, MetaData, DeadLineSeconds);{nl}"
            f"\treturn handle;{nl}"
            f"}}"
        )

    text = SERVICE_CPP_CALL.sub(call, text)

    def connect(m):
        i, nl = m.group("indent"), m.group("nl")
        return (
            m.group(0)
            + f"{i}if (d->Channel == nullptr) {{{nl}"
            + f"{i}\t// refused (no endpoint, or TLS without a pinned CA in Shipping): report a failure{nl}"
            + f"{i}\tOnServiceStateChanged.Broadcast(EGrpcServiceState::TransientFailure);{nl}"
            + f"{i}\treturn;{nl}"
            + f"{i}}}{nl}"
        )

    text = CONNECT_CHANNEL.sub(connect, text)
    text = re.sub(r"UE_LOG\(LogTurboLink, Warning, (TEXT\(\"Connect to )", r"UE_LOG(LogTurboLink, Log, \1", text)
    text = text.replace(
        "if (d->Channel == nullptr) return EGrpcServiceState::NotCreate;",
        "if (d->Channel == nullptr || d->Channel->RpcChannel == nullptr) return EGrpcServiceState::NotCreate;",
    )
    leftovers = [p for p in ("AddToRoot", "LambdaWrapper") if p in text]
    return text, leftovers


WRAPPER_CLASS = re.compile(r"UCLASS\(\)\r?\nclass U\w+LambdaWrapper : public UObject\r?\n\{.*?\r?\n\};\r?\n?", re.S)
WRAPPER_IMPL = re.compile(r"void U\w+LambdaWrapper::\w+\(.*?\r?\n\}\r?\n?", re.S)


def transform_private_h(text):
    nl = nl_of(text)
    text = WRAPPER_CLASS.sub("", text)
    text = re.sub(r'#include "\w+Service_Private\.generated\.h"\r?\n', "", text)
    return text.rstrip() + nl


def transform_private_cpp(text):
    nl = nl_of(text)
    text = WRAPPER_IMPL.sub("", text)
    return text.rstrip() + nl


# --------------------------------------------------------------------------------------------
# 4. Marshaling.cpp
# --------------------------------------------------------------------------------------------

ENUM_CAST = re.compile(r"StaticCast<(EGrpc\w+)>\(")


# An optional message field, out and in. The generator reads through the pointer without a look at it, and
# makes an empty message of one that was not received.
OPTIONAL_OUT = re.compile(
    r"^    TURBOLINK_TO_GRPC\(in->(\w+)\.Get\(\), out->mutable_(\w+)\(\)\);(\r?)$", re.M)
OPTIONAL_IN = re.compile(
    r"(?<!\)\)\n)(?<!\)\)\r\n)^    \{(\r?)\n"  # not below the guard of an earlier run
    r"(        (\w+) field;\r?\n"
    r"        GRPC_TO_TURBOLINK\(&\(in->(\w+)\(\)\), &field\);\r?\n"
    r"        out->(\w+) = MakeShareable\(new \3\(field\)\);\r?\n"
    r"    \})(\r?)$", re.M)
# A message of a oneof: the case is sent also when its message was never made.
ONEOF_OUT = re.compile(
    r"^        TURBOLINK_TO_GRPC\(in->(\w+\.\w+)\.Get\(\), out->mutable_(\w+)\(\)\);(\r?)$", re.M)

POINTER_OUT = re.compile(r"TURBOLINK_TO_GRPC\(in->([\w.]+)\.Get\(\),")
POINTER_IN = re.compile(r"out->(\w+) = MakeShareable\(")


def guard_optional_messages(text):
    text = OPTIONAL_OUT.sub(
        r"    if (in->\1.IsValid())\3\n    {\3\n"
        r"        TURBOLINK_TO_GRPC(in->\1.Get(), out->mutable_\2());\3\n    }\3", text)
    text = OPTIONAL_IN.sub(
        r"    out->\5.Reset();\1\n    if (in->has_\4())\1\n    {\1\n\2\6", text)
    return ONEOF_OUT.sub(
        r"        if (in->\1.IsValid())\3\n        {\3\n"
        r"            TURBOLINK_TO_GRPC(in->\1.Get(), out->mutable_\2());\3\n        }\3\n"
        r"        else\3\n        {\3\n            out->mutable_\2();\3\n        }\3", text)


def unguarded_messages(text):
    """The conversions of an optional message that do not look whether it is there."""
    lines = text.splitlines()
    left = []
    for i, line in enumerate(lines):
        before = "\n".join(lines[max(0, i - 4):i])
        found = POINTER_OUT.search(line)
        if found and f"if (in->{found[1]}.IsValid())" not in before:
            left.append(f"line {i + 1}: {found[1]} is sent without a check that it is set")
        found = POINTER_IN.search(line)
        if found and "if (in->has_" not in before:
            left.append(f"line {i + 1}: {found[1]} is made without a check that it was received")
    return left


PB_CLASS = re.compile(r"class_definition:(mmo\.[\w.]+)\)(.*?)class_scope:\1\)", re.S)
PB_OPTIONAL = re.compile(r"^  // optional \.?[\w.]+ (\w+) = \d+", re.M)
RECEIVE = re.compile(r"^void GRPC_TO_TURBOLINK\(const ::([\w:]+)\* in, (\w+)\* out\)\r?\n\{.*?^\}", re.S | re.M)
SEND = re.compile(r"^void TURBOLINK_TO_GRPC\(const \w+\* in, ::([\w:]+)\* out\)\r?\n\{.*?^\}", re.S | re.M)


PB_MONEY = re.compile(r"^  // \.mmo\.type\.v1\.Money (\w+) = \d+", re.M)


def message_key(name):
    """One name for a message, however it is written: mmo.x.v1.Outer.Inner or mmo::x::v1::Outer_Inner."""
    return re.sub(r"\W+", "_", name)


def optional_fields(text):
    """The `optional` fields of the messages in a .pb.h, by message. Fields of a message type are left
    out: they are pointers (guard_optional_messages)."""
    found = {}
    for message in PB_CLASS.finditer(text):
        fields = [f for f in PB_OPTIONAL.findall(message[2])
                  if not re.search(rf"(?<!string)\* (?:\w+ )?mutable_{f}\(", message[2])]
        if fields:
            found[message_key(message[1])] = fields
    return found


def flag_optional_fields(text, optional):
    """Reads and writes the flags of the optional fields. Returns the text, {(struct, field)} of the
    flags, and what could not be converted."""
    names, flags, left = {}, set(), []

    def receive(match):
        body = match[0]
        for field in optional.get(message_key(match[1]), ()):
            line = re.search(rf"^    out->(\w+)=.*\bin->{field}\(\).*;(\r?)$", body, re.M)
            if not line:
                left.append(f"{match[1]}: {field} is received without its flag")
                continue
            names[message_key(match[1]), field] = line[1]
            flags.add((match[2], line[1]))
            flag = f"    out->bHas{line[1]}=in->has_{field}();{line[2]}"
            if flag not in body:
                body = body[:line.end()] + "\n" + flag + body[line.end():]
        return body

    def send(match):
        body = match[0]
        for field in optional.get(message_key(match[1]), ()):
            name = names.get((message_key(match[1]), field))
            body = re.sub(
                rf"^    (out->set_{field}\(.*\);)(\r?)$",
                lambda m: f"    if (in->bHas{name}){m[2]}\n    {{{m[2]}\n        {m[1]}{m[2]}\n    }}{m[2]}",
                body, flags=re.M)
            if name is None or f"if (in->bHas{name})" not in body:
                left.append(f"{match[1]}: {field} is sent without its flag")
        return body

    text = RECEIVE.sub(receive, text)
    return SEND.sub(send, text), flags, left


PLAIN_IN = re.compile(r"^    GRPC_TO_TURBOLINK\(&\(in->(\w+)\(\)\), &\(out->(\w+)\)\);(\r?)$", re.M)
PLAIN_OUT = re.compile(
    r"^(    TURBOLINK_TO_GRPC\(&\(in->(\w+)\), out->mutable_(\w+)\(\)\);)(\r?)$(?!\n    if \(.*ByteSizeLong)", re.M)


def money_fields(text):
    """The plain fields of an amount of money in a .pb.h, by message."""
    return {message_key(m[1]): PB_MONEY.findall(m[2]) for m in PB_CLASS.finditer(text)}


def drop_empty_messages(text, money):
    """An empty message of a plain message field is not sent, unless it is money or the flag of a *Request
    message says so. Returns the text and {(struct, field)} of the flags."""
    flags = set()

    def is_request(match):
        return match[1].endswith("Request")

    def receive(match):
        def field(line):
            if line[1] in money.get(message_key(match[1]), ()):
                return line[0]
            flags.add((match[2], line[2]))
            flag = f"    out->bHas{line[2]}=in->has_{line[1]}();{line[3]}"
            return line[0] if flag in match[0] else line[0] + "\n" + flag
        return PLAIN_IN.sub(field, match[0]) if is_request(match) else match[0]

    def send(match):
        def field(line):
            if line[3] in money.get(message_key(match[1]), ()):
                return line[0]
            keep = f"!in->bHas{line[2]} && " if is_request(match) else ""
            return f"{line[1]}{line[4]}\n    if ({keep}out->{line[3]}().ByteSizeLong() == 0) {{ out->clear_{line[3]}(); }}{line[4]}"
        return PLAIN_OUT.sub(field, match[0])

    return SEND.sub(send, RECEIVE.sub(receive, text)), flags


def transform_message_h(text, flags):
    """Adds the flags to the structs. Returns the text and the flags it found a struct for."""
    done = set()

    def is_plain(line):
        return line.startswith("    FGrpc")

    def struct(match):
        body = match[0]
        for owner, name in sorted(flags):
            if owner != match[1]:
                continue
            line = re.search(rf"^    [^\s/][^\n;]* {name}(?: = [^\n;]+)?;(\r?)$", body, re.M)
            if not line:
                continue
            done.add((owner, name))
            if f"bool bHas{name} = false;" not in body:
                end = line[1] + "\n"
                body = (body[:line.end()] + "\n" + end
                        + f"    // Whether {name} was received; without it {'an empty ' if is_plain(line[0]) else ''}{name} is not sent." + end
                        + "    UPROPERTY(BlueprintReadWrite, Category = TurboLink)" + end
                        + f"    bool bHas{name} = false;{line[1]}" + body[line.end():])
        return body

    return re.sub(r"^struct (\w+) : public FGrpcMessage\r?\n\{.*?^\};", struct, text, flags=re.S | re.M), done


def transform_marshaling_cpp(text):
    nl = nl_of(text)
    text = guard_optional_messages(text)
    text = ENUM_CAST.sub(r"TurboLinkEnumCast<\1>(", text)
    if "TurboLinkEnumCast<" in text and '#include "TurboLinkGrpcEnumCast.h"' not in text:
        anchor = "//Generated by TurboLink CodeGenerator, do not edit!"
        if anchor in text:
            text = text.replace(anchor, anchor + nl + '#include "TurboLinkGrpcEnumCast.h"', 1)
        else:
            text = '#include "TurboLinkGrpcEnumCast.h"' + nl + text
    return text, unguarded_messages(text)


# --------------------------------------------------------------------------------------------
# 6. Method table / manifest
# --------------------------------------------------------------------------------------------

KIND_BY_TEMPLATE = {
    "GrpcContext_Ping_Pong": "Unary",
    "GrpcContext_Ping_Stream": "ServerStream",
    "GrpcContext_Stream_Pong": "ClientStream",
    "GrpcContext_Stream_Stream": "BidiStream",
}


def audience_of(service):
    if service.endswith("GameServerService"):
        return "GameServer"
    if service.endswith("AdminService") or service.endswith("OpsService"):
        return "Admin"
    return "Player"


def collect_methods(root):
    kinds = {}
    for d in sorted(os.listdir(os.path.join(root, "Private"))):
        full = os.path.join(root, "Private", d)
        if not (os.path.isdir(full) and d.startswith("S")):
            continue
        for f in sorted(os.listdir(full)):
            if f.endswith("Context.h"):
                for m in re.finditer(r"class GrpcContext_(\w+?)_(\w+) : public (GrpcContext_\w+)<", read(os.path.join(full, f))):
                    kinds[(m.group(1), m.group(2))] = KIND_BY_TEMPLATE.get(m.group(3), "Unary")

    methods = []
    pb = os.path.join(root, "Private", "pb")
    for base, _, files in os.walk(pb):
        for f in sorted(files):
            if not f.endswith(".grpc.pb.cc"):
                continue
            for arr in re.finditer(r"static const char\* (\w+)_method_names\[\] = \{(.*?)\};", read(os.path.join(base, f)), re.S):
                for name in re.findall(r'"/([\w.]+)/(\w+)"', arr.group(2)):
                    proto_service, method = name
                    service = proto_service.rsplit(".", 1)[-1]
                    methods.append((proto_service, service, method, kinds.get((service, method), "Unary"), audience_of(service)))
    methods.sort()
    return methods


def emit_method_table(root, methods, writer):
    lines = [
        "// Generated by Tools/postprocess_generated.py from the generated gRPC code. Do not edit.",
        '#include "TurboLinkMethodTable.h"',
        "",
        "namespace",
        "{",
        "\tconst FTurboLinkMethodInfo GTurboLinkMethods[] =",
        "\t{",
    ]
    for proto_service, service, method, kind, audience in methods:
        lines.append(
            f'\t\t{{ "{proto_service}", "{service}", "{method}", ETurboLinkMethodKind::{kind}, ETurboLinkServiceAudience::{audience} }},'
        )
    if not methods:
        lines.append('\t\t{ "", "", "", ETurboLinkMethodKind::Unary, ETurboLinkServiceAudience::Player },')
    lines += [
        "\t};",
        "}",
        "",
        "TArrayView<const FTurboLinkMethodInfo> TurboLinkMethodTable::GetMethods()",
        "{",
        f"\treturn TArrayView<const FTurboLinkMethodInfo>(GTurboLinkMethods, {len(methods)});",
        "}",
        "",
    ]
    writer.write(os.path.join(root, "Private", "SMmoApiManifest", "TurboLinkMethodTable.cpp"), "\r\n".join(lines))


def file_audience(rel):
    name = os.path.basename(rel)
    m = re.match(r"(\w+?(?:GameServerService|AdminService|OpsService|Service))", name)
    if m:
        return audience_of(m.group(1))
    return "Common"


def emit_manifest(root, methods, writer):
    files = {}
    for side in ("Public", "Private"):
        for d in sorted(os.listdir(os.path.join(root, side))):
            full = os.path.join(root, side, d)
            if not (os.path.isdir(full) and d.startswith("S") and d != "SMmoApiManifest"):
                continue
            for f in sorted(os.listdir(full)):
                rel = f"{side}/{d}/{f}"
                files[rel] = file_audience(rel)
    services = {}
    for proto_service, service, method, kind, audience in methods:
        services.setdefault(service, {"proto": proto_service, "audience": audience, "methods": []})["methods"].append(
            {"name": method, "kind": kind}
        )
    manifest = {
        "comment": "Audience of every generated file and service. Input of the per-audience module layout (ADR-002).",
        "modules": {
            "Common": "MMOApiPlayer",
            "Player": "MMOApiPlayer",
            "GameServer": "MMOApiGameServer",
            "Admin": "MMOApiAdmin",
        },
        "services": services,
        "files": files,
    }
    writer.write(os.path.join(root, "Private", "SMmoApiManifest", "api_manifest.json"),
                 json.dumps(manifest, indent=2, sort_keys=True).replace("\n", "\r\n") + "\r\n")


# --------------------------------------------------------------------------------------------
# 7. Unity grouping
# --------------------------------------------------------------------------------------------

def group_unity(root, writer):
    private = os.path.join(root, "Private")
    for d in sorted(os.listdir(private)):
        full = os.path.join(private, d)
        if not (os.path.isdir(full) and d.startswith("S") and d != "SMmoApiManifest"):
            continue
        unity_name = f"{d}.Unity.cpp"
        members = []
        for f in sorted(os.listdir(full)):
            if f == unity_name:
                continue
            if f.endswith(".cpp"):
                writer.rename(os.path.join(full, f), os.path.join(full, f[:-4] + ".inl"))
                members.append(f[:-4] + ".inl")
            elif f.endswith(".inl"):
                members.append(f)
        if not members:
            continue
        body = [
            f"// Generated by Tools/postprocess_generated.py: one translation unit for {d}. Do not edit.",
            "// The members are the generator's .cpp files, renamed to .inl so UnrealBuildTool does not",
            "// compile them on their own.",
        ] + [f'#include "{m}"' for m in sorted(set(members))] + [""]
        writer.write(os.path.join(full, unity_name), "\r\n".join(body))


# --------------------------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("root", help="TurboLinkGrpc module directory (holds Public/ and Private/)")
    ap.add_argument("--unity", action="store_true")
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()

    root = os.path.abspath(args.root)
    writer = Writer(args.check)
    problems = []

    private = os.path.join(root, "Private")
    public = os.path.join(root, "Public")

    optional, money = {}, {}
    for folder, _, files in os.walk(os.path.join(private, "pb", "mmo")):
        for f in sorted(files):
            if f.endswith(".pb.h") and not f.endswith(".grpc.pb.h"):
                header = read(os.path.join(folder, f))
                optional.update(optional_fields(header))
                money.update(money_fields(header))
    flags = set()

    lambdas_by_service = {}
    for d in sorted(os.listdir(public)):
        full = os.path.join(public, d)
        if not (os.path.isdir(full) and d.startswith("S")):
            continue
        for f in sorted(os.listdir(full)):
            path = os.path.join(full, f)
            if f.endswith("Service.h"):
                text, lambdas = transform_service_h(read(path))
                lambdas_by_service[f[: -len(".h")]] = lambdas
                writer.write(path, text)

    for d in sorted(os.listdir(private)):
        full = os.path.join(private, d)
        if not (os.path.isdir(full) and d.startswith("S")):
            continue
        for f in sorted(os.listdir(full)):
            path = os.path.join(full, f)
            stem, ext = os.path.splitext(f)
            if ext not in (".cpp", ".inl", ".h"):
                continue
            text = read(path)
            new = text
            if ext in (".cpp", ".inl") and stem.endswith("Context"):
                new, left = transform_context_cpp(text)
                problems += [f"{path}: {p}" for p in left]
            elif ext in (".cpp", ".inl") and stem.endswith("Client"):
                new = transform_client_cpp(text)
            elif ext in (".cpp", ".inl") and stem.endswith("Service"):
                new, left = transform_service_cpp(text, lambdas_by_service.get(stem, {}))
                problems += [f"{path}: {p}" for p in left]
            elif ext == ".h" and stem.endswith("Service_Private"):
                new = transform_private_h(text)
            elif ext in (".cpp", ".inl") and stem.endswith("Service_Private"):
                new = transform_private_cpp(text)
            elif ext in (".cpp", ".inl") and stem.endswith("Marshaling"):
                new, left = transform_marshaling_cpp(text)
                new, found, unflagged = flag_optional_fields(new, optional)
                new, plain = drop_empty_messages(new, money)
                flags |= found | plain
                problems += [f"{path}: {p}" for p in left + unflagged]
            writer.write(path, new)

    placed = set()
    for d in sorted(os.listdir(public)):
        full = os.path.join(public, d)
        if os.path.isdir(full) and d.startswith("S"):
            for f in sorted(os.listdir(full)):
                if f.endswith("Message.h"):
                    path = os.path.join(full, f)
                    text, done = transform_message_h(read(path), flags)
                    placed |= done
                    writer.write(path, text)
    problems += [f"{public}: {owner} has no place for the flag of {name}" for owner, name in sorted(flags - placed)]

    methods = collect_methods(root)
    emit_method_table(root, methods, writer)

    if args.unity:
        group_unity(root, writer)

    emit_manifest(root, methods, writer)

    for p in problems:
        print(f"[WARN] not post-processed: {p}")
    print(f"[INFO] post-processed {len(writer.changed)} file(s); {len(methods)} methods in the method table.")
    if args.check and writer.changed:
        for c in writer.changed[:50]:
            print(f"  would change {c}")
        return 1
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
