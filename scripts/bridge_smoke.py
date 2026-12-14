#!/usr/bin/env python3
"""Check a running Autolink bridge with a live Protobuf writer.

Usage: python3 scripts/bridge_smoke.py ws://127.0.0.1:8765 channel/chatter
Requires websockets and protobuf in the test environment.
"""
import argparse
import asyncio
import base64
import json
import os
import re
import signal
import socket
import ssl
import struct
import subprocess
import tempfile
from contextlib import ExitStack
from pathlib import Path
from uuid import uuid4
from urllib.parse import urlsplit, urlunsplit

import websockets
from websockets.exceptions import ConnectionClosed, InvalidHandshake
from google.protobuf import descriptor_pb2, descriptor_pool, json_format, message_factory


async def receive(ws, predicate):
    async def matching_message():
        while True:
            message = await ws.recv()
            value = json.loads(message) if isinstance(message, str) else message
            if predicate(value):
                return value

    return await asyncio.wait_for(matching_message(), timeout=10)


def operation(op):
    return lambda value: isinstance(value, dict) and value.get("op") == op


async def command(ws, op, expected, **fields):
    request_id = op + "-probe"
    await ws.send(json.dumps({"op": op, "id": request_id, **fields}))
    response = await receive(ws, lambda value: isinstance(value, dict)
                             and value.get("id") == request_id)
    assert response["op"] == expected, response
    return response


def topic_frame(value):
    return isinstance(value, bytes) and len(value) >= 13 and value[0] == 1


def message_type(schema):
    pool = descriptor_pool.DescriptorPool()
    files = descriptor_pb2.FileDescriptorSet.FromString(base64.b64decode(schema["schema"]))
    for descriptor in files.file:
        pool.Add(descriptor)
    return message_factory.GetMessageClass(pool.FindMessageTypeByName(schema["schemaName"]))


async def expect_binary_asset_error(ws, request_id, **fields):
    await ws.send(json.dumps({"op": "fetchAsset", "encoding": "binary",
                              "requestId": request_id, **fields}))
    frame = await receive(ws, lambda value: isinstance(value, bytes) and len(value) >= 10
                          and value[0] == 4 and struct.unpack_from("<I", value, 1)[0] == request_id)
    _, _, status, error_length = struct.unpack_from("<BIBI", frame)
    assert status == 1 and error_length == len(frame) - 10 > 0
    assert frame[10:].decode("utf-8")


async def check_disabled_binary_operations(ws, capabilities):
    if "services" not in capabilities:
        await ws.send(struct.pack("<BIII", 2, 1, 75, 4) + b"json{}")
        failure = await receive(ws, operation("serviceCallFailure"))
        assert (failure["serviceId"], failure["callId"]) == (1, 75)
    if "clientPublish" not in capabilities:
        await ws.send(struct.pack("<BI", 1, 76))
        failure = await receive(ws, operation("status"))
        assert failure["channelId"] == 76
    if "assets" not in capabilities:
        await expect_binary_asset_error(ws, 77, uri="asset://disabled.bin")


async def check_controls(ws, info, channel, args, echo_socket):
    capabilities = info["capabilities"]
    if args.service:
        advertised = await receive(ws, lambda value: operation("advertiseServices")(value)
                                   and any(item["name"] == args.service for item in value["services"]))
        service = next(item for item in advertised["services"] if item["name"] == args.service)
        services = await command(ws, "listServices", "serviceCatalog")
        while (all(item["id"] != service["id"] for item in services["services"])
               and "nextAfterServiceId" in services):
            services = await command(ws, "listServices", "serviceCatalog",
                                     afterServiceId=services["nextAfterServiceId"])
        assert any(item["id"] == service["id"] for item in services["services"])
        page = await command(ws, "listServices", "serviceCatalog", limit=1)
        assert len(page["services"]) == 1
        after = page["services"][0]["id"]
        if "nextAfterServiceId" in page:
            assert page["nextAfterServiceId"] == after
        rest = await command(ws, "listServices", "serviceCatalog", afterServiceId=after)
        assert all(item["id"] > after for item in rest["services"])
        await command(ws, "listServices", "status", limit=0)
        if args.binary_service:
            encoding = b"protobuf"
            request = json_format.ParseDict(json.loads(args.request),
                                            message_type(service["request"])())
            frame = (struct.pack("<BIII", 2, service["id"], 71, len(encoding))
                     + encoding + request.SerializeToString())
            await ws.send([frame[:7], frame[7:]])
            response = await receive(ws, lambda value: isinstance(value, bytes)
                                     and len(value) >= 13 and value[0] == 3)
            opcode, service_id, call_id, length = struct.unpack_from("<BIII", response)
            assert (opcode, service_id, call_id) == (3, service["id"], 71)
            assert response[13:13 + length] == encoding
            output = json_format.MessageToDict(
                message_type(service["response"]).FromString(response[13 + length:]))
            unknown_call = struct.pack("<BIII", 2, 0, 72, len(encoding)) + encoding
            await ws.send(unknown_call)
            failure = await receive(ws, lambda value: operation("serviceCallFailure")(value)
                                    and value["callId"] == 72)
            assert failure["serviceId"] == 0
            await ws.send(struct.pack("<BII", 2, service["id"], 73))
            failed_header = await receive(ws, lambda value: operation("serviceCallFailure")(value)
                                          and value["callId"] == 73)
            assert failed_header["serviceId"] == service["id"]
            await ws.send(struct.pack("<BIII", 2, service["id"], 74, 3) + b"cdr")
            failed_encoding = await receive(ws, lambda value: operation("serviceCallFailure")(value)
                                            and value["callId"] == 74)
            assert failed_encoding["serviceId"] == service["id"]
        if not args.binary_service or args.build_dir:
            reply = await command(ws, "callService", "serviceCallResponse",
                                  service=args.service, value=json.loads(args.request))
            if args.binary_service:
                assert reply["value"] == output, reply
            output = reply["value"]
        if args.expect_response is not None:
            assert output == json.loads(args.expect_response), output
    elif "services" not in capabilities:
        await command(ws, "listServices", "status")
    await check_disabled_binary_operations(ws, capabilities)

    assert "diagnostics" in capabilities
    diagnostics = await command(ws, "getDiagnostics", "diagnostics")
    assert diagnostics["activeClients"] >= 1
    assert diagnostics["dataDropped"] == 0
    assert diagnostics["dataDroppedBytes"] == 0
    assert diagnostics["topicFramesSent"] == 0 and diagnostics["topicBytesSent"] == 0
    assert diagnostics["pendingControlRequests"] >= 0
    assert 0 <= diagnostics["pendingControlBytes"] <= 32 * 1024 * 1024

    if "time" in capabilities:
        frame = await receive(ws, lambda value: isinstance(value, bytes)
                              and len(value) == 9 and value[0] == 2)
        assert struct.unpack_from("<Q", frame, 1)[0] > 0

    if args.parameter:
        result = await command(ws, "getParameters", "parameterValues",
                               parameterNames=[args.parameter])
        initial = next(item for item in result["parameters"] if item["name"] == args.parameter)
        await command(ws, "subscribeParameterUpdates", "parameterSubscriptions",
                      parameterNames=[args.parameter])
        notification = await receive(ws, lambda value: operation("parameterValues")(value)
                                     and "id" not in value)
        assert initial in notification["parameters"]
        other_parameter = getattr(args, "remove_service_parameter", None)
        if other_parameter:
            hidden = args.parameter.rsplit("/", 1)[0] + "/hidden_value"
            batch = await command(ws, "getParameters", "parameterValues",
                                  parameterNames=[args.parameter, other_parameter, hidden])
            assert not batch["partial"]
            assert {item["name"] for item in batch["parameters"]} == {args.parameter, other_parameter}
            await command(ws, "subscribeParameterUpdates", "status", parameterNames=[17])
            names = sorted([args.parameter, other_parameter])
            expected_updates = [{"name": other_parameter, "value": False}]
            large_parameter = getattr(args, "large_parameter", None)
            if large_parameter:
                mixed = await command(ws, "getParameters", "parameterValues",
                                      parameterNames=[args.parameter, large_parameter])
                oversized = {"name": large_parameter, "value": None,
                             "error": "Parameter value exceeds the bridge response limit"}
                assert mixed["partial"] and initial in mixed["parameters"]
                assert oversized in mixed["parameters"]
                names = sorted([*names, large_parameter])
                expected_updates.append(oversized)
            expanded = await command(ws, "subscribeParameterUpdates", "parameterSubscriptions",
                                     parameterNames=[])
            assert not expanded["partial"] and expanded["parameterNames"] == names
            notification = await receive(ws, lambda value: operation("parameterValues")(value)
                                         and "id" not in value)
            # Expanding the selection must keep the original watch's last value.
            assert len(notification["parameters"]) == len(expected_updates)
            assert all(item in notification["parameters"] for item in expected_updates)
        if args.set_value is not None:
            change = dict(initial, value=json.loads(args.set_value))
            try:
                result = await command(ws, "setParameters", "setParametersResult", parameters=[change])
                assert result["results"] == [{"name": args.parameter, "ok": True}]
                if change["value"] != initial["value"]:
                    await receive(ws, lambda value: operation("parameterValues")(value)
                                  and "id" not in value and change in value["parameters"])
            finally:
                result = await command(ws, "setParameters", "setParametersResult", parameters=[initial])
                assert result["results"] == [{"name": args.parameter, "ok": True}]
        if other_parameter:
            assert "parameterUnset" in capabilities
            expected = [{"name": args.parameter, "ok": True}]
            await command(echo_socket, "subscribeParameterUpdates", "parameterSubscriptions",
                          parameterNames=[args.parameter])
            await receive(echo_socket, lambda value: operation("parameterValues")(value)
                          and "id" not in value and initial in value["parameters"])
            try:
                result = await command(ws, "setParameters", "setParametersResult",
                                       parameters=[{"name": args.parameter}])
                assert result["results"] == expected
                deleted = {"name": args.parameter, "value": None}
                await receive(ws, lambda value: operation("parameterValues")(value)
                              and "id" not in value and deleted in value["parameters"])
                await receive(echo_socket, lambda value: operation("parameterValues")(value)
                              and "id" not in value and deleted in value["parameters"])
                result = await command(ws, "getParameters", "parameterValues",
                                       parameterNames=[args.parameter])
                assert not result["partial"] and result["parameters"] == []
                result = await command(ws, "setParameters", "setParametersResult",
                                       parameters=[deleted])
                assert result["results"] == expected
            finally:
                result = await command(ws, "setParameters", "setParametersResult", parameters=[initial])
                assert result["results"] == expected
            await receive(echo_socket, lambda value: operation("parameterValues")(value)
                          and "id" not in value and initial in value["parameters"])
            await command(echo_socket, "unsubscribeParameterUpdates", "parameterSubscriptions",
                          parameterNames=[args.parameter])
            cleared = await command(ws, "unsubscribeParameterUpdates", "parameterSubscriptions",
                                    parameterNames=[])
            assert cleared["parameterNames"] == names
            cleared_again = await command(ws, "unsubscribeParameterUpdates", "parameterSubscriptions",
                                          parameterNames=[])
            assert cleared_again["parameterNames"] == []

    if args.asset:
        uri, local_file = args.asset
        result = await command(ws, "fetchAsset", "fetchAssetResponse", uri=uri)
        assert result["ok"] and base64.b64decode(result["data"]) == Path(local_file).read_bytes()
        denied = await command(ws, "fetchAsset", "fetchAssetResponse", uri="asset://../outside")
        assert not denied["ok"]
        if args.asset_denied:
            denied = await command(ws, "fetchAsset", "fetchAssetResponse", uri=args.asset_denied)
            assert not denied["ok"]
        await ws.send(json.dumps({"op": "fetchAsset", "uri": uri,
                                  "encoding": "binary", "requestId": 83}))
        frame = await receive(ws, lambda value: isinstance(value, bytes)
                              and len(value) >= 10 and value[0] == 4)
        _, request_id, status, error_length = struct.unpack_from("<BIBI", frame)
        assert (request_id, status, error_length) == (83, 0, 0)
        assert frame[10:] == Path(local_file).read_bytes()
        await expect_binary_asset_error(ws, 0, uri=17)
        await expect_binary_asset_error(ws, 84, uri="asset://missing-fixture-resource")
        if args.asset_denied:
            await expect_binary_asset_error(ws, 85, uri=args.asset_denied)
        if getattr(args, "package_asset", None):
            package_uri, package_file = args.package_asset
            result = await command(ws, "fetchAsset", "fetchAssetResponse", uri=package_uri)
            assert result["ok"] and base64.b64decode(result["data"]) == package_file.read_bytes()
            assert "assetVersions" in capabilities
            version = result["version"]
            confirmed = await command(ws, "fetchAsset", "fetchAssetResponse", uri=package_uri,
                                      offset=0, length=2, ifVersion=version)
            assert confirmed["ok"] and confirmed["version"] == version
            replacement = package_file.with_suffix(".new")
            replacement.write_bytes(package_file.read_bytes()[::-1])
            replacement.replace(package_file)
            changed = await command(ws, "fetchAsset", "fetchAssetResponse", uri=package_uri,
                                    offset=0, length=2, ifVersion=version)
            assert not changed["ok"] and changed["message"] == "Asset version changed"
            fresh = await command(ws, "fetchAsset", "fetchAssetResponse", uri=package_uri,
                                  offset=0, length=2)
            assert fresh["ok"] and fresh["version"] != version
            assert base64.b64decode(fresh["data"]) == package_file.read_bytes()[:2]
            alias = package_uri.replace("package://", "asset://", 1)
            await expect_binary_asset_error(ws, 86, uri=alias)
            await expect_binary_asset_error(ws, 87, uri="package://fixture_package/meshes/linked.bin")
            assert "assetRanges" in capabilities
            assert "assetMetadata" in capabilities
            large_uri = package_uri.rsplit("/", 1)[0] + "/large.bin"
            whole = await command(ws, "fetchAsset", "fetchAssetResponse", uri=large_uri)
            assert not whole["ok"]
            metadata = await command(ws, "fetchAsset", "fetchAssetResponse",
                                     uri=large_uri, metadataOnly=True)
            assert metadata["ok"] and metadata["totalSize"] == 8 * 1024 * 1024 + 4
            assert metadata["version"] and "data" not in metadata
            denied = await command(ws, "fetchAsset", "fetchAssetResponse",
                                   uri=alias, metadataOnly=True)
            assert not denied["ok"] and "version" not in denied and "totalSize" not in denied
            await expect_binary_asset_error(ws, 90, uri=large_uri, metadataOnly=True)
            page = await command(ws, "fetchAsset", "fetchAssetResponse", uri=large_uri,
                                 offset=8 * 1024 * 1024 - 1, length=64)
            assert page["ok"] and page["offset"] == 8 * 1024 * 1024 - 1
            assert page["totalSize"] == 8 * 1024 * 1024 + 4
            assert base64.b64decode(page["data"]) == b"\x00tail"
            await ws.send(json.dumps({"op": "fetchAsset", "uri": large_uri,
                                      "encoding": "binary", "requestId": 88,
                                      "ifVersion": metadata["version"],
                                      "offset": 8 * 1024 * 1024, "length": 2}))
            frame = await receive(ws, lambda value: isinstance(value, bytes)
                                  and len(value) >= 10 and value[0] == 4)
            assert struct.unpack_from("<BIBI", frame) == (4, 88, 0, 0)
            assert frame[10:] == b"ta"
            await expect_binary_asset_error(ws, 89, uri=large_uri, offset=0, length=0)

    if args.publish_topic:
        assert "clientPublish" in capabilities
        value = json.loads(args.publish_value)
        await command(ws, "advertise", "clientAdvertiseResult", channelId=91,
                      topic=args.publish_topic, schemaName=channel["schemaName"], encoding="json")
        send_limit = getattr(args, "fixture_send_limit", None)
        if send_limit:
            before = await command(echo_socket, "getDiagnostics", "diagnostics")
            oversized = base64.b64encode(b"x" * (send_limit * 2)).decode("ascii")
            await command(ws, "publish", "publishResult", channelId=91,
                          value={"content": oversized})

            async def wait_for_drop():
                while True:
                    after = await command(echo_socket, "getDiagnostics", "diagnostics")
                    assert after["queuedDataBytes"] + after["inFlightDataBytes"] <= send_limit
                    if after["dataDroppedBytes"] - before["dataDroppedBytes"] >= send_limit * 2:
                        assert after["dataDropped"] > before["dataDropped"]
                        return
                    await asyncio.sleep(0.05)

            await asyncio.wait_for(wait_for_drop(), timeout=10)
            control = await command(ws, "getDiagnostics", "diagnostics")
            assert control["dataDropped"] == diagnostics["dataDropped"]
        await command(ws, "publish", "publishResult", channelId=91, value=value)
        if args.expect_publish_echo:
            schema = message_type(channel)
            expected = json_format.ParseDict(value, schema())
            await receive(echo_socket, lambda frame: topic_frame(frame)
                          and struct.unpack_from("<I", frame, 1)[0] == 33
                          and schema.FromString(frame[13:]) == expected)
        assert "clientPublishAck" in capabilities
        for channel_id, request_id, expected_op in ((91, 601, "publishResult"),
                                                      (92, 602, "status")):
            frame = struct.pack("<BII", 3, channel_id, request_id)
            frame += json.dumps(value).encode("utf-8")
            await ws.send([frame[:4], frame[4:]])
            response = await receive(ws, lambda value: isinstance(value, dict)
                                     and value.get("id") == request_id)
            assert response["op"] == expected_op and response["channelId"] == channel_id
            if expected_op == "publishResult":
                assert response["ok"]
                if args.expect_publish_echo:
                    await receive(echo_socket, lambda frame: topic_frame(frame)
                                  and struct.unpack_from("<I", frame, 1)[0] == 33
                                  and schema.FromString(frame[13:]) == expected)
        await command(ws, "unadvertise", "clientUnadvertiseResult", channelId=91)


async def expect_handshake_denied(url, **options):
    try:
        async with websockets.connect(url, **options):
            raise AssertionError("WebSocket handshake unexpectedly succeeded")
    except InvalidHandshake:
        return


def websocket_options(args):
    headers = ({"Authorization": "Bearer " + Path(args.token_file).read_text().splitlines()[0]}
               if args.token_file else None)
    options = dict(subprotocols=["autolink.websocket.v1"], origin=args.origin,
                   additional_headers=headers, max_size=32 * 1024 * 1024)
    if args.tls_ca:
        options["ssl"] = ssl.create_default_context(cafile=args.tls_ca)
    return options


async def check_client_limit(args):
    options = websocket_options(args)
    async with websockets.connect(args.url, **options) as first:
        await receive(first, operation("serverInfo"))
        async with websockets.connect(args.url, **options) as second:
            await receive(second, operation("serverInfo"))
            await expect_handshake_denied(args.url, **options)
            assert (await command(first, "getDiagnostics", "diagnostics"))["activeClients"] == 2

        async def wait_for_released_slot():
            while True:
                try:
                    async with websockets.connect(args.url, **options) as replacement:
                        await receive(replacement, operation("serverInfo"))
                        return
                except InvalidHandshake:
                    await asyncio.sleep(0.02)

        await asyncio.wait_for(wait_for_released_slot(), timeout=3)


async def measure_topic_client(args, index):
    async with websockets.connect(args.url, **websocket_options(args)) as ws:
        await receive(ws, operation("serverInfo"))
        notice = await receive(ws, lambda value: operation("advertise")(value)
                               and any(row["topic"] == args.topic for row in value["channels"]))
        channel = next(row for row in notice["channels"] if row["topic"] == args.topic)
        loop = asyncio.get_running_loop()
        subscription_started = loop.time()
        await command(ws, "subscribe", "subscribeResult",
                      subscriptions=[{"id": 1, "channelId": channel["id"]}])
        await receive(ws, topic_frame)
        first_frame_ms = (loop.time() - subscription_started) * 1000
        before = await command(ws, "getDiagnostics", "diagnostics")
        frames = received_bytes = 0
        started = loop.time()

        async def count_frames():
            nonlocal frames, received_bytes
            while loop.time() - started < args.measure_seconds:
                message = await ws.recv()
                if topic_frame(message):
                    frames += 1
                    received_bytes += len(message)
                    if frames % 64 == 0:
                        await asyncio.sleep(0)

        try:
            await asyncio.wait_for(count_frames(), timeout=args.measure_seconds)
        except asyncio.TimeoutError:
            pass
        elapsed = loop.time() - started
        after = await command(ws, "getDiagnostics", "diagnostics")
        counters = ("topicFramesSent", "topicBytesSent", "dataDropped", "dataDroppedBytes")
        return {
            "client": index,
            "firstFrameMs": first_frame_ms,
            "elapsedSeconds": elapsed,
            "receivedFrames": frames,
            "receivedBytes": received_bytes,
            "receivedFramesPerSecond": frames / elapsed,
            "receivedBytesPerSecond": received_bytes / elapsed,
            "serverCounterDelta": {field: after[field] - before[field] for field in counters},
            "queuedDataBytesAtEnd": after["queuedDataBytes"],
            "queuedDataFramesAtEnd": after["queuedDataFrames"],
        }


async def measure_topic(args):
    clients = await asyncio.gather(*(measure_topic_client(args, index + 1)
                                     for index in range(args.measure_clients or 1)))
    return {"topic": args.topic, "clients": clients}


async def check(args):
    url, topic = args.url, args.topic
    connection_options = websocket_options(args)
    if connection_options["additional_headers"] is not None:
        await expect_handshake_denied(url, **dict(connection_options, additional_headers=None))
    if getattr(args, "fixture_browser_token", False):
        token = Path(args.token_file).read_text().splitlines()[0].encode("ascii")
        credential = "autolink.auth." + base64.urlsafe_b64encode(token).decode("ascii").rstrip("=")
        browser = dict(connection_options, additional_headers=None,
                       subprotocols=["autolink.websocket.v1", credential])
        async with websockets.connect(url, **browser) as socket:
            assert socket.subprotocol == "autolink.websocket.v1"
            await receive(socket, operation("serverInfo"))
        await expect_handshake_denied(url, **dict(browser, origin=None))
        await expect_handshake_denied(url, **dict(browser, origin="file://"))
        async with websockets.connect(
            url, **dict(connection_options, origin="file://")
        ) as desktop:
            assert desktop.subprotocol == "autolink.websocket.v1"
            await receive(desktop, operation("serverInfo"))
        await expect_handshake_denied(url, **dict(browser, subprotocols=[credential]))
        await expect_handshake_denied(url, **dict(browser, additional_headers={"Authorization": "Bearer wrong"}))
        wrong = credential[:-1] + ("A" if credential[-1] != "A" else "B")
        await expect_handshake_denied(url, **dict(browser, subprotocols=["autolink.websocket.v1", wrong]))
    await expect_handshake_denied(
        url, **dict(connection_options, origin=f"https://{uuid4().hex}.invalid"))
    await expect_handshake_denied(url, **dict(connection_options, subprotocols=None))
    endpoint = urlsplit(url)
    wrong_route = urlunsplit(endpoint._replace(path="/not-the-bridge"))
    await expect_handshake_denied(wrong_route, **connection_options)
    async with (
        websockets.connect(url, **connection_options) as first,
        websockets.connect(url, **connection_options) as second,
    ):
        assert first.subprotocol == "autolink.websocket.v1"
        info = await receive(first, operation("serverInfo"))
        assert "connectionGraph" in info["capabilities"], "missing connection graph"
        second_info = await receive(second, operation("serverInfo"))
        assert info["sessionId"] == second_info["sessionId"], "session differs per client"

        for ws, subscription_id in ((first, 11), (second, 22)):
            message = await receive(
                ws, lambda value: operation("advertise")(value)
                and any(channel["topic"] == topic for channel in value["channels"])
            )
            channel = next(item for item in message["channels"] if item["topic"] == topic)
            schema = descriptor_pb2.FileDescriptorSet.FromString(base64.b64decode(channel["schema"]))
            pool = descriptor_pool.DescriptorPool()
            for descriptor in schema.file:
                pool.Add(descriptor)
            pool.FindMessageTypeByName(channel["schemaName"])
            await ws.send(json.dumps({
                "op": "subscribe",
                "subscriptions": [{"id": subscription_id, "channelId": channel["id"]}],
            }))

        await first.send(json.dumps({"op": "subscribeConnectionGraph"}))
        graph = await receive(first, operation("connectionGraphUpdate"))
        assert graph["snapshot"]
        assert any(entry["name"] == topic and entry["publisherIds"]
                   for entry in graph["publishedTopics"])
        for ws, expected_id in ((first, 11), (second, 22)):
            frame = await receive(ws, topic_frame)
            opcode, subscription_id, timestamp = struct.unpack_from("<BIQ", frame)
            assert opcode == 1 and subscription_id == expected_id and timestamp > 0

        if getattr(args, "fixture_send_limit", None):
            assert "subscriptionRateLimit" in info["capabilities"]
            subscription = {"id": 11, "channelId": channel["id"]}
            limited = await command(first, "subscribe", "subscribeResult",
                                    subscriptions=[dict(subscription, minIntervalMs=60_000)])
            assert limited["ok"]
            await receive(first, topic_frame)
            for _ in range(3):
                await receive(second, topic_frame)
            async def wait_for_rate_limit():
                while True:
                    await first.send(json.dumps({"op": "getDiagnostics", "id": "limited-topic"}))
                    meter = await receive(first, lambda value: topic_frame(value)
                                          or (isinstance(value, dict) and value.get("id") == "limited-topic"))
                    assert operation("diagnostics")(meter), "limited subscription emitted an extra frame"
                    if meter["topicFramesRateLimited"] > 0:
                        return
                    await asyncio.sleep(0.05)

            await asyncio.wait_for(wait_for_rate_limit(), timeout=5)
            invalid = await command(first, "subscribe", "subscribeResult",
                                     subscriptions=[dict(subscription, minIntervalMs=60_001)])
            assert not invalid["ok"]
            normal = await command(first, "subscribe", "subscribeResult",
                                   subscriptions=[dict(subscription, minIntervalMs=0)])
            assert normal["ok"]
            for _ in range(2):
                await receive(first, topic_frame)

            assert "subscriptionMaxPayload" in info["capabilities"]
            assert "subscriptionUpdateLimits" in info["capabilities"]
            rejected = await command(
                first, "subscribe", "subscribeResult",
                subscriptions=[dict(subscription, maxPayloadBytes=0)])
            assert not rejected["ok"]
            bounded = await command(
                first, "subscribe", "subscribeResult",
                subscriptions=[dict(subscription, maxPayloadBytes=1)])
            assert bounded["ok"]
            for _ in range(3):
                peer_sample = await receive(second, topic_frame)
                assert len(peer_sample[13:]) > 1

            async def wait_for_oversized_sample():
                while True:
                    await first.send(json.dumps({
                        "op": "getDiagnostics", "id": "oversized-topic",
                    }))
                    meter = await receive(first, lambda value: topic_frame(value)
                                          or (isinstance(value, dict)
                                              and value.get("id") == "oversized-topic"))
                    assert operation("diagnostics")(meter), "oversized sample reached the client"
                    if meter["topicFramesOversized"] > 0:
                        return
                    await asyncio.sleep(0.05)

            await asyncio.wait_for(wait_for_oversized_sample(), timeout=5)
            resumed = await command(first, "subscribe", "subscribeResult",
                                    subscriptions=[dict(subscription, maxPayloadBytes=None)])
            assert resumed["ok"]
            restored_sample = await receive(first, topic_frame)
            assert struct.unpack_from("<I", restored_sample, 1)[0] == subscription["id"]

        for delta in (True, False):
            reply = await command(second, "subscribeConnectionGraph", "connectionGraphSubscription",
                                  delta=delta)
            assert reply["subscribed"] and reply["delta"] == delta
            snapshot = await receive(second, operation("connectionGraphUpdate"))
            assert snapshot["snapshot"]
            assert snapshot["revision"] >= 0 and "baseRevision" not in snapshot
            assert any(row["name"] == topic for row in snapshot["publishedTopics"])
        await command(second, "subscribeConnectionGraph", "status", resync="true")
        reply = await command(second, "subscribeConnectionGraph", "connectionGraphSubscription",
                              delta=False, resync=True)
        assert reply["subscribed"] and not reply["delta"]
        refreshed = await receive(second, operation("connectionGraphUpdate"))
        assert refreshed["snapshot"] and refreshed["revision"] >= snapshot["revision"]

        async def ping_between_fragments():
            yield '{"op":"getDiagnostics",'
            pong = await first.ping(bytes(range(125)))
            await asyncio.wait_for(pong, timeout=5)
            yield '"id":"分片-diagnostics"}'

        await first.send(ping_between_fragments())
        await receive(first, lambda value: operation("diagnostics")(value)
                      and value.get("id") == "分片-diagnostics")

        await first.send("{")
        missing_op = await receive(first, operation("status"))
        assert missing_op["level"] == 2
        await first.send(json.dumps({"id": "bad-op", "op": 17, "binary": "client"}))
        bad_op = await receive(first, lambda value: operation("status")(value)
                               and value.get("id") == "bad-op")
        assert bad_op["level"] == 2
        await first.send('{"op":"getDiagnostics","id":"nul-prefix"}\x00{}')
        nul_reply = await receive(first, lambda value: operation("status")(value)
                                  or (isinstance(value, dict) and value.get("id") == "nul-prefix"))
        assert operation("status")(nul_reply)
        meter = await command(first, "getDiagnostics", "diagnostics")
        if getattr(args, "fixture_send_limit", None):
            assert meter["activeClients"] == 2
        assert meter["topicFramesSent"] >= 1
        assert meter["topicBytesSent"] >= 13 * meter["topicFramesSent"]
        assert meter["queuedDataFrames"] >= 0 and meter["queuedControlFrames"] >= 0

        reply = await command(first, "subscribe", "subscribeResult", subscriptions=[
            {"id": 11, "channelId": channel["id"]},
            {"id": 12, "channelId": channel["id"]},
            {"id": 13, "channelId": 0},
            {"id": -1, "channelId": channel["id"]},
        ])
        assert not reply["ok"]
        assert reply["results"] == [
            {"subscriptionId": 11, "ok": True},
            {"subscriptionId": 12, "ok": False, "message": "Channel already subscribed"},
            {"subscriptionId": 13, "ok": False, "message": "Unknown channel ID"},
            {"ok": False, "message": "Invalid subscription ID"},
        ]
        reply = await command(first, "unsubscribe", "unsubscribeResult", subscriptionIds=[11])
        assert reply["ok"] and reply["results"] == [{"subscriptionId": 11, "ok": True}]
        await first.send(json.dumps({"op": "getDiagnostics", "id": "after-unsubscribe"}))
        next_frame = await receive(first, lambda value: topic_frame(value)
                                   or (isinstance(value, dict) and value.get("id") == "after-unsubscribe"))
        assert operation("diagnostics")(next_frame), "retired subscription still received data"
        remaining = await receive(second, topic_frame)
        assert struct.unpack_from("<I", remaining, 1)[0] == 22
        await second.close(code=1000, reason="bridge smoke 完成")
        assert (second.close_code, second.close_reason) == (1000, "bridge smoke 完成")
        if getattr(args, "fixture_send_limit", None):
            meter = await command(first, "getDiagnostics", "diagnostics")
            assert meter["activeClients"] == 1
        # Reusing the same channel after the last unsubscribe must start streaming again.
        await asyncio.sleep(0.5)
        await first.send(json.dumps({
            "op": "subscribe",
            "subscriptions": [{"id": 33, "channelId": channel["id"]}],
        }))
        frame = await receive(
            first, lambda value: topic_frame(value) and struct.unpack_from("<I", value, 1)[0] == 33
        )
        assert frame[0] == 1
        async with websockets.connect(url, **connection_options) as controls:
            controls_info = await receive(controls, operation("serverInfo"))
            await check_controls(controls, controls_info, channel, args, first)


def stop_process(process):
    if process.poll() is None:
        process.send_signal(signal.SIGINT)
        try:
            process.wait(timeout=4)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def launch(stack, command, output, env):
    with output.open("wb") as log:
        process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, env=env)
    stack.callback(stop_process, process)
    return process


async def wait_ready(process, output, marker):
    async def poll():
        while marker not in output.read_text(errors="replace"):
            if process.poll() is not None:
                raise RuntimeError(f"{process.args[0]} exited with code {process.returncode}")
            await asyncio.sleep(0.05)

    await asyncio.wait_for(poll(), timeout=10)


async def check_service_restart(args):
    options = websocket_options(args)
    async with (
        websockets.connect(args.url, **options) as watcher,
        websockets.connect(args.url, **options) as caller,
    ):
        async def advertised():
            notice = await receive(watcher, lambda value: operation("advertiseServices")(value)
                                   and any(item["name"] == args.service
                                           for item in value["services"]))
            return next(item for item in notice["services"] if item["name"] == args.service)

        previous = await advertised()
        before = await command(caller, "getDiagnostics", "diagnostics")
        restart = args.service.rsplit("/", 1)[0] + "/restart_service"
        reply = await command(caller, "setParameters", "setParametersResult",
                              parameters=[{"name": restart, "value": True}])
        assert reply["results"] == [{"name": restart, "ok": True}]
        await receive(watcher, lambda value: operation("unadvertiseServices")(value)
                      and previous["id"] in value["serviceIds"])
        current = await advertised()
        assert current["id"] > previous["id"]
        assert current["request"] == previous["request"]
        assert current["response"] == previous["response"]

        async def wait_for_catalog_refresh():
            while True:
                stats = await command(caller, "getDiagnostics", "diagnostics")
                if stats["serviceCatalogTopologyRefreshes"] > before["serviceCatalogTopologyRefreshes"]:
                    return
                await asyncio.sleep(0.02)

        await asyncio.wait_for(wait_for_catalog_refresh(), timeout=3)
        encoding = b"json"
        payload = args.request.encode()
        await watcher.send(struct.pack("<BIII", 2, previous["id"], 99, len(encoding))
                           + encoding + payload)
        stale = await receive(watcher, lambda value: operation("serviceCallFailure")(value)
                              and value.get("callId") == 99)
        assert stale["serviceId"] == previous["id"]

        encoding = b"protobuf"
        payload = json_format.ParseDict(json.loads(args.request),
                                        message_type(current["request"])()).SerializeToString()
        await watcher.send(struct.pack("<BIII", 2, current["id"], 100, len(encoding))
                           + encoding + payload)
        frame = await receive(watcher, lambda value: isinstance(value, bytes)
                              and len(value) >= 13 and value[0] == 3)
        assert struct.unpack_from("<BIII", frame) == (3, current["id"], 100, len(encoding))
        assert frame[13:13 + len(encoding)] == encoding
        result = message_type(current["response"]).FromString(frame[13 + len(encoding):])
        assert json_format.MessageToDict(result) == json.loads(args.expect_response)

        reply = await command(caller, "callService", "serviceCallResponse",
                              service=args.service, value=json.loads(args.request))
        assert reply["value"] == json.loads(args.expect_response)


async def check_fixture_departure(args, fixture):
    async with websockets.connect(args.url, **websocket_options(args)) as ws:
        channel = service_id = None
        while channel is None or service_id is None:
            notice = await receive(ws, lambda value: operation("advertise")(value)
                                   or operation("advertiseServices")(value))
            if notice["op"] == "advertise":
                channel = next((row for row in notice["channels"] if row["topic"] == args.topic), channel)
            else:
                service_id = next((row["id"] for row in notice["services"]
                                   if row["name"] == args.service), service_id)
        channel_id = channel["id"]
        await command(ws, "subscribeConnectionGraph", "status", delta="true")
        reply = await command(ws, "subscribeConnectionGraph", "connectionGraphSubscription",
                              delta=True)
        assert reply["subscribed"] and reply["delta"]
        snapshot = await receive(ws, operation("connectionGraphUpdate"))
        assert snapshot["snapshot"]
        assert any(row["name"] == args.service for row in snapshot["advertisedServices"])
        caller = args.service.rsplit("/", 1)[0] + "_caller"
        assert {"name": args.service, "callerIds": [caller]} in snapshot["calledServices"]
        assert any(row["name"] == args.publish_topic and row["subscriberIds"]
                   for row in snapshot["subscribedTopics"])
        auxiliary = args.publish_topic + "_aux"
        async with websockets.connect(args.url, **websocket_options(args)) as control:
            publication = {"id": 94, "topic": args.publish_topic,
                           "schemaName": "autolink.examples.Chatter", "encoding": "json"}
            reply = await command(control, "advertise", "clientAdvertiseResult", channels=[
                publication, dict(publication, id=95, topic=auxiliary, encoding="protobuf"),
                publication, dict(publication, id=96, topic=args.topic), None,
            ])
            assert not reply["ok"] and reply["results"] == [
                {"channelId": 94, "ok": True},
                {"channelId": 95, "ok": True},
                {"channelId": 94, "ok": False, "message": "Channel ID already advertised by this client"},
                {"channelId": 96, "ok": False, "message": "Publication topic is not allowed"},
                {"ok": False, "message": "Invalid channel ID"},
            ]

            async def wait_for_publications():
                pending = {args.publish_topic, auxiliary}
                while pending:
                    added = await receive(ws, operation("connectionGraphUpdate"))
                    assert not added["snapshot"]
                    assert all(row["name"] != args.topic for row in added["publishedTopics"])
                    pending.difference_update(row["name"] for row in added["publishedTopics"]
                                              if row["publisherIds"])
            await asyncio.wait_for(wait_for_publications(), timeout=10)
            await command(ws, "subscribe", "subscribeResult",
                          subscriptions=[{"id": 93, "channelId": channel_id}])
            await receive(ws, topic_frame)
            sample = message_type(channel)(seq=7098).SerializeToString()
            await control.send(struct.pack("<BI", 1, 95) + sample)
            await receive(ws, lambda frame: topic_frame(frame) and frame[13:] == sample)

            foreign = await command(ws, "unadvertise", "clientUnadvertiseResult", channelIds=[94])
            assert not foreign["ok"]
            reply = await command(control, "unadvertise", "clientUnadvertiseResult", channelIds=[94, 98])
            assert not reply["ok"] and reply["results"] == [
                {"channelId": 94, "ok": True},
                {"channelId": 98, "ok": False, "message": "Channel was not advertised by this client"},
            ]
            cleared = await receive(ws, lambda value: operation("connectionGraphUpdate")(value)
                                    and {"name": args.publish_topic, "publisherIds": []}
                                    in value["publishedTopics"])
            assert not cleared["snapshot"] and args.publish_topic not in cleared["removedTopics"]
            assert all(row["name"] != args.publish_topic for row in cleared["subscribedTopics"])
        await receive(ws, lambda value: operation("connectionGraphUpdate")(value)
                      and {"name": auxiliary, "publisherIds": []} in value["publishedTopics"])

        async with websockets.connect(args.url, **websocket_options(args)) as control:
            request = {"name": args.remove_service_parameter, "value": True}
            await receive(control, lambda value: operation("advertiseServices")(value)
                          and any(row["id"] == service_id for row in value["services"]))
            reply = await command(control, "setParameters", "setParametersResult",
                                  parameters=[request])
            assert reply["results"] == [{"name": request["name"], "ok": True}]
            await receive(control, lambda value: operation("unadvertiseServices")(value)
                          and service_id in value["serviceIds"])

        graph_removed = catalog_removed = False
        async def wait_for_service_removal():
            nonlocal graph_removed, catalog_removed
            while not (graph_removed and catalog_removed):
                notice = await receive(ws, lambda value: operation("connectionGraphUpdate")(value)
                                       or operation("unadvertiseServices")(value))
                if notice["op"] == "connectionGraphUpdate":
                    if args.service in notice["removedServices"]:
                        assert not notice["snapshot"]
                        assert notice["revision"] == notice["baseRevision"] + 1
                        assert all(row["name"] != args.topic for row in notice["publishedTopics"])
                        graph_removed = True
                else:
                    catalog_removed |= service_id in notice["serviceIds"]
        await asyncio.wait_for(wait_for_service_removal(), timeout=10)

        # Removing a service must leave the same node's telemetry online.
        assert fixture.poll() is None
        await receive(ws, lambda frame: topic_frame(frame)
                      and struct.unpack_from("<I", frame, 1)[0] == 93)

        stopped = await command(ws, "unsubscribeConnectionGraph", "connectionGraphSubscription")
        assert not stopped["subscribed"]
        await command(ws, "subscribeConnectionGraph", "connectionGraphSubscription", delta=True)
        snapshot = await receive(ws, operation("connectionGraphUpdate"))
        assert snapshot["snapshot"]
        publisher_ids = next(row["publisherIds"] for row in snapshot["publishedTopics"]
                             if row["name"] == args.topic)
        assert not any(row["name"] == args.service for row in snapshot["advertisedServices"])
        assert {"name": args.service, "callerIds": [caller]} in snapshot["calledServices"]

        async with websockets.connect(args.url, **websocket_options(args)) as control:
            reply = await command(control, "setParameters", "setParametersResult", parameters=[
                {"name": args.remove_service_parameter, "value": False},
            ])
            assert reply["results"][0]["ok"]
        cleared_callers = await receive(ws, lambda value: operation("connectionGraphUpdate")(value)
                                        and {"name": args.service, "callerIds": []}
                                        in value.get("calledServices", []))
        assert not cleared_callers["snapshot"]

        await asyncio.to_thread(stop_process, fixture)
        assert fixture.returncode == 0, f"Fixture exited with code {fixture.returncode}"
        async def wait_for_topic_removal():
            topic_removed = channel_removed = False
            removed_nodes = set()
            while not (topic_removed and channel_removed and removed_nodes.issuperset(publisher_ids)):
                notice = await receive(ws, lambda value: operation("connectionGraphUpdate")(value)
                                       or operation("unadvertise")(value))
                if notice["op"] == "connectionGraphUpdate":
                    assert not notice["snapshot"]
                    topic_removed |= args.topic in notice["removedTopics"]
                    removed_nodes.update(notice["removedNodes"])
                else:
                    channel_removed |= channel_id in notice["channelIds"]
        await asyncio.wait_for(wait_for_topic_removal(), timeout=10)
        reply = await command(ws, "unsubscribe", "unsubscribeResult", subscriptionIds=[93])
        assert not reply["ok"]
        assert reply["results"] == [
            {"subscriptionId": 93, "ok": False, "message": "Unknown subscription ID"},
        ]


def loopback_port():
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        return reservation.getsockname()[1]


async def check_json_schemas(args, prefix):
    common = {"detail": {"counter": "42"}, "payloads": ["/w=="], "labels": {"left": 7}}
    expected = {
        prefix + "/version_older": (101, dict(common, olderValue="v")),
        prefix + "/version_newer": (102, dict(common, newerValue="v")),
    }
    async with websockets.connect(args.url, **websocket_options(args)) as ws:
        info = await receive(ws, operation("serverInfo"))
        channels = {}
        native = {}
        while channels.keys() != expected.keys():
            notice = await receive(ws, operation("advertise"))
            for channel in notice["channels"]:
                if channel["topic"] in expected:
                    assert channel["encoding"] == "json"
                    assert channel["schemaEncoding"] == "jsonschema"
                    assert channel["schemaName"] == "autolink.examples.bridge_fixture.Versioned"
                    native[channel["topic"]] = message_type(
                        dict(channel, schema=channel["protobufSchema"]))
                    schema = json.loads(channel["schema"])
                    assert schema["$schema"] == "https://json-schema.org/draft/2020-12/schema"
                    props = schema["properties"]
                    expected_fields = expected[channel["topic"]][1].keys()
                    assert props.keys() == set(expected_fields) | {"next"}
                    name = "olderValue" if channel["topic"].endswith("older") else "newerValue"
                    assert props[name] == {"type": "string"}
                    assert props["next"] == {"$ref": "#"}
                    detail_ref = props["detail"]["$ref"].removeprefix("#/$defs/")
                    assert schema["$defs"][detail_ref]["properties"]["counter"]["type"] == "string"
                    assert props["payloads"] == {
                        "type": "array", "items": {"type": "string", "contentEncoding": "base64"},
                    }
                    assert props["labels"] == {
                        "type": "object", "additionalProperties": {"type": "integer"},
                    }
                    channels[channel["topic"]] = channel["id"]
        older = channels[prefix + "/version_older"]
        newer = channels[prefix + "/version_newer"]
        await ws.send(json.dumps({"op": "subscribe", "id": "ordered-subscribe",
                                  "subscriptions": [
            {"id": 101, "channelId": older},
            {"id": 101, "channelId": newer},
            {"id": 102, "channelId": newer},
        ]}))
        reply = await receive(ws, lambda value: topic_frame(value)
                              or (isinstance(value, dict) and value.get("id") == "ordered-subscribe"))
        assert operation("subscribeResult")(reply), "first topic frame overtook its subscription result"
        # Both streams must retain their original IDs after a conflicting request.
        assert not reply["ok"]
        assert reply["results"] == [
            {"subscriptionId": 101, "ok": True},
            {"subscriptionId": 101, "ok": False, "message": "Subscription ID already in use"},
            {"subscriptionId": 102, "ok": True},
        ]
        pending = dict(expected.values())
        while pending:
            frame = await receive(ws, topic_frame)
            _, subscription_id, timestamp = struct.unpack_from("<BIQ", frame)
            if subscription_id in pending:
                assert timestamp == 0, "topic timestamp advanced while the mock clock was paused"
                actual = json.loads(frame[13:])
                assert actual == pending.pop(subscription_id), actual
        assert "time" in info["capabilities"]
        publisher = await command(ws, "advertise", "clientAdvertiseResult",
                                  channelId=89, topic="/clock", encoding="json",
                                  schemaName="autolink.proto.Clock")
        assert publisher["ok"]
        for timestamp in (5_000_000_000, 2_000_000_000):
            published = await command(ws, "publish", "publishResult",
                                      channelId=89, value={"clock": str(timestamp)})
            assert published["ok"]
            await receive(ws, lambda value: isinstance(value, bytes)
                          and len(value) == 9
                          and struct.unpack("<BQ", value) == (2, timestamp))
            await receive(ws, lambda value: topic_frame(value)
                          and struct.unpack_from("<Q", value, 5)[0] == timestamp)
        limited = await command(ws, "subscribe", "subscribeResult", subscriptions=[
            {"id": 101, "channelId": older, "minIntervalMs": 60_000},
        ])
        assert limited["ok"]

        async def wait_for_skipped_encode():
            while True:
                diagnostics = await command(ws, "getDiagnostics", "diagnostics")
                skipped = diagnostics["jsonEncodesSkippedByRateLimit"]
                if skipped > 0:
                    assert skipped <= diagnostics["topicFramesRateLimited"]
                    return
                await asyncio.sleep(0.05)

        await asyncio.wait_for(wait_for_skipped_encode(), timeout=5)
        retired = await command(ws, "unsubscribe", "unsubscribeResult",
                                subscriptionIds=[101])
        assert retired["ok"]
        frame = await receive(ws, topic_frame)
        assert struct.unpack_from("<I", frame, 1)[0] == 102
        resumed = await command(ws, "subscribe", "subscribeResult",
                                subscriptions=[{"id": 103, "channelId": older}])
        assert resumed["ok"]
        frame = await receive(ws, lambda value: topic_frame(value)
                              and struct.unpack_from("<I", value, 1)[0] != 102)
        assert struct.unpack_from("<I", frame, 1)[0] == 103
        assert json.loads(frame[13:]) == expected[prefix + "/version_older"][1]
        rejected = await command(ws, "subscribe", "subscribeResult",
                                 subscriptions=[{"id": 103, "channelId": older,
                                                 "encoding": "protobuf"}])
        assert not rejected["ok"]
        async with websockets.connect(args.url, **websocket_options(args)) as second:
            hello = await receive(second, operation("serverInfo"))
            assert "subscriptionProtobuf" in hello["capabilities"]
            result = await command(second, "subscribe", "subscribeResult",
                                   subscriptions=[{"id": 104, "channelId": older,
                                                   "encoding": "protobuf"}])
            assert result["ok"]
            binary = await receive(second, topic_frame)
            assert struct.unpack_from("<I", binary, 1)[0] == 104
            message = native[prefix + "/version_older"].FromString(binary[13:])
            assert json_format.MessageToDict(message) == expected[prefix + "/version_older"][1]
            text = await receive(ws, lambda value: topic_frame(value)
                                 and struct.unpack_from("<I", value, 1)[0] == 103)
            assert json.loads(text[13:]) == expected[prefix + "/version_older"][1]
        await check_disabled_binary_operations(ws, info["capabilities"])
        assert set(info["capabilities"]) == {
            "diagnostics", "parameters", "rawTopics", "subscriptionRateLimit",
            "subscriptionLatestOnly", "subscriptionProtobuf",
            "subscriptionMaxPayload",
        }
        result = await command(ws, "getParameters", "parameterValues",
                               parameterNames=[args.parameter])
        assert any(item["name"] == args.parameter for item in result["parameters"])
        await command(ws, "subscribeParameterUpdates", "status", parameterNames=[args.parameter])
        await command(ws, "setParameters", "status", parameters=[{"name": args.parameter}])
        await command(ws, "subscribeConnectionGraph", "status")
        await command(ws, "getDiagnostics", "diagnostics")


async def check_rosout(args, prefix):
    topic = "/autolink/rosout"
    async with websockets.connect(args.url, **websocket_options(args)) as ws:
        notice = await receive(ws, lambda value: operation("advertise")(value)
                               and any(row["topic"] == topic for row in value["channels"]))
        channel = next(row for row in notice["channels"] if row["topic"] == topic)
        assert channel["schemaName"] == "autolink.proto.Log"
        assert channel["encoding"] == "protobuf"
        log_type = message_type(channel)
        result = await command(ws, "subscribe", "subscribeResult",
                               subscriptions=[{"id": 1, "channelId": channel["id"]}])
        assert result["ok"]
        frame = await receive(ws, lambda value: topic_frame(value)
                              and log_type.FromString(value[13:]).name == prefix)
        log = log_type.FromString(frame[13:])
        assert log.level == 3 and log.message == "bridge fixture log \x01"
        assert log.timestamp.sec == 123 and log.timestamp.nsec == 0


async def check_raw_topic(args, prefix):
    topic = prefix + "/raw"
    async with websockets.connect(args.url, **websocket_options(args)) as ws:
        info = await receive(ws, operation("serverInfo"))
        assert "rawTopics" in info["capabilities"]
        notice = await receive(ws, lambda value: operation("advertise")(value)
                               and any(row["topic"] == topic for row in value["channels"]))
        channel = next(row for row in notice["channels"] if row["topic"] == topic)
        assert channel["encoding"] == "raw" and channel["schema"] == ""
        assert channel["schemaName"] == "autolink.message.RawMessage"
        assert "schemaEncoding" not in channel
        result = await command(ws, "subscribe", "subscribeResult",
                               subscriptions=[{"id": 1, "channelId": channel["id"]}])
        assert result["ok"]
        frame = await receive(ws, topic_frame)
        assert struct.unpack_from("<I", frame, 1)[0] == 1
        assert frame[13:] == b"\x00\xff\x80"
        if "clientPublishRaw" not in info["capabilities"]:
            return
        assert "raw" in info["supportedEncodings"]
        publication = {"channelId": 7, "topic": topic, "encoding": "raw",
                       "schemaName": channel["schemaName"]}
        conflict = await command(ws, "advertise", "status",
                                 **dict(publication, topic=args.publish_topic))
        assert "conflicts" in conflict["message"]
        ready = await command(ws, "advertise", "clientAdvertiseResult", **publication)
        assert ready["ok"]
        await command(ws, "publish", "status", channelId=7, value="not base64 data")
        for payload, binary in ((b"\x80\x00\xff", True), (b"\xff\x80\x00", False)):
            if binary:
                frame = struct.pack("<BI", 1, 7) + payload
                await ws.send([frame[:3], frame[3:]])
            else:
                data = base64.b64encode(payload).decode("ascii")
                await command(ws, "publish", "publishResult", channelId=7, data=data)
            await receive(ws, lambda value: topic_frame(value) and value[13:] == payload)


async def check_inline_publication(args, prefix):
    package = "autolink.examples.bridge_upload"
    dependency = descriptor_pb2.FileDescriptorProto(
        name="bridge_upload_detail.proto", package=package, syntax="proto3")
    root = descriptor_pb2.FileDescriptorProto(
        name="bridge_upload_message.proto", package=package, syntax="proto3",
        dependency=[dependency.name])
    field = descriptor_pb2.FieldDescriptorProto
    dependency.message_type.add(name="Detail").field.add(
        name="label", number=1, label=field.LABEL_OPTIONAL, type=field.TYPE_STRING)
    root.message_type.add(name="Upload").field.add(
        name="detail", number=1, label=field.LABEL_OPTIONAL, type=field.TYPE_MESSAGE,
        type_name=f".{package}.Detail")
    collision = descriptor_pb2.FileDescriptorProto(
        name="collision.proto", package="autolink.examples", syntax="proto3")
    collision.message_type.add(name="Chatter")

    def schema(*files):
        data = descriptor_pb2.FileDescriptorSet(file=files).SerializeToString()
        return base64.b64encode(data).decode("ascii")

    topic = prefix + "/uploaded"
    publication = dict(channelId=97, topic=topic, schemaName=f"{package}.Upload",
                       encoding="json", schemaEncoding="protobuf")
    async with (
        websockets.connect(args.url, **websocket_options(args)) as publisher,
        websockets.connect(args.url, **websocket_options(args)) as reader,
    ):
        info = await receive(publisher, operation("serverInfo"))
        assert "clientPublishSchema" in info["capabilities"]
        initial = await receive(reader, operation("advertise"))
        assert any(row["topic"] == args.topic for row in initial["channels"])
        assert all(row["topic"] != topic for row in initial["channels"])
        invalid = await command(publisher, "advertise", "status", schema=schema(root), **publication)
        assert invalid["message"] == "Invalid or oversized inline publication schema"
        invalid = await command(
            publisher, "advertise", "status", schema=schema(collision),
            **dict(publication, topic=args.publish_topic, schemaName="autolink.examples.Chatter"))
        assert invalid["message"] == "Inline publication schema conflicts with the known definition"

        # The input order is reversed on purpose. The announcement must be dependency-first.
        reply = await command(publisher, "advertise", "clientAdvertiseResult",
                              schema=schema(root, dependency), **publication)
        assert reply["ok"]
        notice = await receive(reader, lambda value: operation("advertise")(value)
                               and any(row["topic"] == topic for row in value["channels"]))
        channel = next(row for row in notice["channels"] if row["topic"] == topic)
        async with websockets.connect(args.url, **websocket_options(args)) as newcomer:
            snapshot = await receive(newcomer, operation("advertise"))
            assert channel in snapshot["channels"]
        advertised = descriptor_pb2.FileDescriptorSet.FromString(base64.b64decode(channel["schema"]))
        assert [file.name for file in advertised.file] == [dependency.name, root.name]
        await command(reader, "subscribe", "subscribeResult",
                      subscriptions=[{"id": 97, "channelId": channel["id"]}])

        value = {"detail": {"label": "uploaded"}}
        message = message_type(channel)
        for _ in range(8):
            await command(publisher, "publish", "publishResult", channelId=97, value=value)
            try:
                frame = await asyncio.wait_for(receive(reader, topic_frame), timeout=0.5)
            except asyncio.TimeoutError:
                continue
            assert json_format.MessageToDict(message.FromString(frame[13:])) == value
            break
        else:
            raise AssertionError("The inline-schema publication did not reach its subscriber")
        limited = await command(
            reader, "subscribe", "subscribeResult",
            subscriptions=[{"id": 97, "channelId": channel["id"], "minIntervalMs": 60_000}])
        assert limited["ok"]
        before = await command(reader, "getDiagnostics", "diagnostics")
        await command(publisher, "publish", "publishResult", channelId=97,
                      value={"detail": {"label": "x" * args.fixture_send_limit}})

        async def wait_for_budget_drop():
            while True:
                stats = await command(reader, "getDiagnostics", "diagnostics")
                if stats["dataDropped"] > before["dataDropped"]:
                    return
                await asyncio.sleep(0.02)

        await asyncio.wait_for(wait_for_budget_drop(), timeout=3)
        await command(publisher, "publish", "publishResult", channelId=97, value=value)
        recovered = await receive(reader, topic_frame)
        assert json_format.MessageToDict(message.FromString(recovered[13:])) == value
        try:
            await command(publisher, "callService", "serviceCallResponse",
                          service=args.service,
                          value={"requestKey": "73", "label": "bridge-publication-conflict-on"})
            await receive(reader, lambda notice: operation("unadvertise")(notice)
                          and channel["id"] in notice["channelIds"])
            conflict = await command(publisher, "publish", "status", channelId=97, value=value)
            assert conflict["message"] == "Publication schema conflicts with channel endpoints"
        finally:
            await command(publisher, "callService", "serviceCallResponse",
                          service=args.service,
                          value={"requestKey": "73", "label": "bridge-publication-conflict-off"})
        restored = await receive(reader, lambda notice: operation("advertise")(notice)
                                 and any(row["topic"] == topic for row in notice["channels"]))
        channel = next(row for row in restored["channels"] if row["topic"] == topic)
        await command(publisher, "publish", "publishResult", channelId=97, value=value)
        await command(publisher, "unadvertise", "clientUnadvertiseResult", channelId=97)
        await receive(reader, lambda value: operation("unadvertise")(value)
                      and channel["id"] in value["channelIds"])
        async with websockets.connect(args.url, **websocket_options(args)) as newcomer:
            snapshot = await receive(newcomer, operation("advertise"))
            assert any(row["topic"] == args.topic for row in snapshot["channels"])
            assert all(row["topic"] != topic for row in snapshot["channels"])


async def check_native_parameter_events(args, topic_prefix):
    name = args.parameter
    event_topic = topic_prefix + "/__parameter_events"
    options = websocket_options(args)
    async with (
        websockets.connect(args.url, **options) as watcher,
        websockets.connect(args.url, **options) as caller,
    ):
        catalog = await receive(watcher, operation("advertise"))
        assert all(row["topic"] != event_topic for row in catalog["channels"])
        reply = await command(caller, "advertise", "clientAdvertiseResult",
                              channels=[{"id": 98, "topic": event_topic,
                                         "schemaName": "autolink.proto.ParameterEvent"}])
        assert not reply["ok"] and reply["results"] == [
            {"channelId": 98, "ok": False, "message": "Publication topic is not allowed"},
        ]
        await command(watcher, "subscribeParameterUpdates", "parameterSubscriptions",
                      parameterNames=[name])

        async def next_value():
            message = await receive(
                watcher, lambda value: operation("parameterValues")(value)
                and "id" not in value
                and any(item["name"] == name for item in value["parameters"]))
            return next(item["value"] for item in message["parameters"]
                        if item["name"] == name)

        assert await next_value() == 7
        await command(caller, "callService", "serviceCallResponse",
                      service=args.service,
                      value={"requestKey": "73", "label": "bridge-parameter-events"})
        assert [await next_value() for _ in range(4)] == [8, 7, None, 7]


async def check_parameter_precision(args, prefix):
    name = prefix + "/fixture_precision"
    async with websockets.connect(args.url, **websocket_options(args)) as ws:
        try:
            for kind, value in (
                ("int64", "9223372036854775807"),
                ("int64", "-9223372036854775808"),
                ("float64", 1),
                ("float64", "-0"),
                ("float64", "NaN"),
                ("float64", "Infinity"),
                ("float64", "-Infinity"),
            ):
                entry = {"name": name, "type": kind, "value": value}
                result = await command(ws, "setParameters", "setParametersResult", parameters=[entry])
                assert result["results"] == [{"name": name, "ok": True}]
                result = await command(ws, "getParameters", "parameterValues", parameterNames=[name])
                assert result["parameters"] == [entry], result
            overflow = {"name": name, "type": "int64", "value": "9223372036854775808"}
            result = await command(ws, "setParameters", "setParametersResult", parameters=[overflow])
            assert result["results"] == [{"name": name, "ok": False}]
            result = await command(ws, "getParameters", "parameterValues", parameterNames=[name])
            assert result["parameters"] == [{"name": name, "type": "float64", "value": "-Infinity"}]
        finally:
            result = await command(ws, "setParameters", "setParametersResult", parameters=[{"name": name}])
            assert result["results"] == [{"name": name, "ok": True}]


async def check_nested_parameter_routes(args, prefix):
    name = prefix + "/nested/value"
    async with websockets.connect(args.url, **websocket_options(args)) as ws:
        async def call_fixture(label):
            return await command(ws, "callService", "serviceCallResponse",
                                 service=args.service,
                                 value={"requestKey": "73", "label": label})

        await call_fixture("bridge-nested-parameters-on")
        try:
            async def wait_for_nested_node():
                while True:
                    reply = await command(ws, "getParameters", "parameterValues",
                                          parameterNames=[name])
                    if reply["parameters"] == [{"name": name, "value": 29}]:
                        return
                    await asyncio.sleep(0.02)

            await asyncio.wait_for(wait_for_nested_node(), timeout=4)
            for fields in ({}, {"parameterNames": [name, args.parameter]}):
                reply = await command(ws, "getParameters", "parameterValues", **fields)
                matching = [item for item in reply["parameters"] if item["name"] == name]
                assert matching == [{"name": name, "value": 29}], matching
            reply = await command(ws, "setParameters", "setParametersResult",
                                  parameters=[{"name": name, "value": 31}])
            assert reply["results"] == [{"name": name, "ok": True}]
            reply = await command(ws, "getParameters", "parameterValues")
            matching = [item for item in reply["parameters"] if item["name"] == name]
            assert matching == [{"name": name, "value": 31}], matching
        finally:
            await call_fixture("bridge-nested-parameters-off")


async def check_parameter_poll_isolation(args, prefix):
    name = prefix + "_legacy/slow_value"
    options = websocket_options(args)
    async with (
        websockets.connect(args.url, **options) as watcher,
        websockets.connect(args.url, **options) as caller,
    ):
        async def call_fixture(label):
            return await command(caller, "callService", "serviceCallResponse",
                                 service=args.service,
                                 value={"requestKey": "73", "label": label})

        await call_fixture("bridge-legacy-poll-on")
        try:
            await command(watcher, "subscribeParameterUpdates", "parameterSubscriptions",
                          parameterNames=[name])

            async def probe_during_read():
                while True:
                    reply = await call_fixture("bridge-legacy-poll-probe")
                    if base64.b64decode(reply["value"]["echoedLabel"]) == b"active":
                        return
                    await asyncio.sleep(0.02)

            await asyncio.wait_for(probe_during_read(), timeout=5)
            sample = await receive(watcher, lambda value: operation("parameterValues")(value)
                                   and {"name": name, "value": 7} in value["parameters"])
            assert "id" not in sample
        finally:
            await command(watcher, "unsubscribeParameterUpdates",
                          "parameterSubscriptions", parameterNames=[name])
            await call_fixture("bridge-legacy-poll-off")


async def check_parameter_update_pages(args, prefix):
    values = {f"{prefix}/fixture_page_{index}": str(index) * (220 * 1024)
              for index in range(5)}
    async with websockets.connect(args.url, **websocket_options(args)) as ws:
        try:
            for name, value in values.items():
                reply = await command(ws, "setParameters", "setParametersResult",
                                      parameters=[{"name": name, "value": value}])
                assert reply["results"] == [{"name": name, "ok": True}]
            reply = await command(ws, "subscribeParameterUpdates", "parameterSubscriptions",
                                  parameterNames=list(values))
            assert not reply["partial"] and set(reply["parameterNames"]) == set(values)
            pending = values.copy()
            pages = 0
            while pending:
                page = await receive(ws, lambda value: operation("parameterValues")(value)
                                     and "id" not in value)
                assert page["parameters"]
                assert len(json.dumps(page, separators=(",", ":")).encode()) <= 1024 * 1024
                for item in page["parameters"]:
                    assert item["value"] == pending.pop(item["name"])
                pages += 1
            assert pages >= 2
        finally:
            await command(ws, "unsubscribeParameterUpdates", "parameterSubscriptions",
                          parameterNames=[])
            reply = await command(ws, "setParameters", "setParametersResult",
                                  parameters=[{"name": name} for name in values])
            assert all(item["ok"] for item in reply["results"])


async def check_service_control_isolation(args):
    options = websocket_options(args)
    async with (
        websockets.connect(args.url, **options) as owner,
        websockets.connect(args.url, **options) as peer,
    ):
        advertised = await command(
            peer, "advertise", "clientAdvertiseResult", channelId=82,
            topic=args.publish_topic, schemaName="autolink.examples.Chatter",
            encoding="json")
        assert advertised["ok"]
        await command(peer, "subscribeParameterUpdates", "parameterSubscriptions",
                      parameterNames=[args.parameter])

        async def wait_for_value(value):
            await receive(peer, lambda item: operation("parameterValues")(item)
                          and any(entry["name"] == args.parameter and entry["value"] == value
                                  for entry in item["parameters"]))

        await wait_for_value(7)
        await owner.send(json.dumps({
            "op": "callService", "id": "isolated-rpc", "service": args.service,
            "value": {"requestKey": "73", "label": "bridge-service-isolation"},
        }))
        await owner.send(json.dumps({"op": "listServices", "id": "after-rpc"}))
        await wait_for_value(8)
        diagnostics = await command(peer, "getDiagnostics", "diagnostics")
        assert diagnostics["activeControlRequests"] >= 1
        assert diagnostics["activeControlRequestBytes"] > 0
        assert (diagnostics["pendingControlBytes"] + diagnostics["activeControlRequestBytes"]
                <= 32 * 1024 * 1024)
        await command(peer, "publish", "publishResult", channelId=82,
                      value={"content": base64.b64encode(b"bridge-peer-during-service").decode()})
        quick = await command(peer, "callService", "serviceCallResponse",
                              service=args.service.rsplit("/", 1)[0] + "/quick",
                              value={"requestKey": "23", "label": "parallel"})
        assert quick["value"]["copiedKey"] == "23"
        ids = {"isolated-rpc", "after-rpc"}
        completed = [
            await receive(owner, lambda value: isinstance(value, dict) and value.get("id") in ids)
            for _ in range(2)
        ]
        assert [item["id"] for item in completed] == ["isolated-rpc", "after-rpc"]
        assert completed[0]["op"] == "serviceCallResponse"
        assert base64.b64decode(completed[0]["value"]["echoedLabel"]) == b"peer-received"
        assert completed[1]["op"] == "serviceCatalog"


async def check_control_round_robin(args):
    async with (
        websockets.connect(args.url, **websocket_options(args)) as busy,
        websockets.connect(args.url, **websocket_options(args)) as peer,
    ):
        publisher = await command(
            busy, "advertise", "clientAdvertiseResult", channelId=83,
            topic=args.publish_topic, schemaName="autolink.examples.Chatter",
            encoding="protobuf")
        assert publisher["ok"]
        for index in range(6):
            await busy.send(json.dumps({
                "op": "callService", "id": f"schedule-{index}", "service": args.service,
                "value": {"label": "bridge-scheduling-probe", "requestKey": str(index)},
            }))
        # Six slow RPCs ahead of this sample make its 1ms queue deadline expire.
        await busy.send(struct.pack("<BIII", 4, 83, 604, 1))

        async def wait_for_backlog():
            while True:
                meter = await command(peer, "getDiagnostics", "diagnostics")
                if meter["pendingControlRequests"] >= 5:
                    return
                await asyncio.sleep(0.02)

        await asyncio.wait_for(wait_for_backlog(), timeout=5)
        await command(peer, "listServices", "serviceCatalog")
        meter = await command(peer, "getDiagnostics", "diagnostics")
        assert meter["pendingControlRequests"] >= 2, "peer waited behind the busy client's backlog"

        await busy.send(json.dumps({
            "op": "fetchAsset", "id": "isolated-asset", "uri": "asset://allowed.bin",
        }))
        early_calls = []

        def asset_ready(value):
            if operation("serviceCallResponse")(value):
                early_calls.append(value)
            return operation("fetchAssetResponse")(value) and value.get("id") == "isolated-asset"

        asset = await receive(busy, asset_ready)
        assert asset["ok"] and base64.b64decode(asset["data"]) == args.asset[1].read_bytes()
        assert len(early_calls) < 6, "asset read waited behind same-connection RPCs"
        for index in range(6):
            response = (early_calls[index] if index < len(early_calls) else
                        await receive(busy, lambda value: isinstance(value, dict)
                                      and str(value.get("id", "")).startswith("schedule-")))
            assert response["op"] == "serviceCallResponse", response
            assert response["id"] == f"schedule-{index}", response
        expired = await receive(busy, lambda value: operation("status")(value)
                                and value.get("id") == 604)
        assert expired["channelId"] == 83
        assert expired["message"] == "Bridge request expired before execution"


async def check_graph_pages(args):
    options = websocket_options(args)
    async with (
        websockets.connect(args.url, **options) as stream,
        websockets.connect(args.url, **options) as pager,
    ):
        info = await receive(pager, operation("serverInfo"))
        assert "connectionGraphPages" in info["capabilities"]
        await command(stream, "subscribeConnectionGraph", "connectionGraphSubscription")
        snapshot = await receive(stream, operation("connectionGraphUpdate"))
        reply = await command(pager, "subscribeConnectionGraph",
                              "connectionGraphSubscription", paged=True)
        assert reply["paged"]
        graph_revision = snapshot["revision"]
        for section, id_field in (
            ("nodes", None),
            ("publishedTopics", "publisherIds"),
            ("subscribedTopics", "subscriberIds"),
            ("advertisedServices", "providerIds"),
            ("calledServices", "callerIds"),
        ):
            expected = sorted([name] for name in snapshot["nodes"]) if not id_field else sorted(
                [edge["name"], node]
                for edge in snapshot[section] for node in edge[id_field])
            fields = {"section": section, "revision": graph_revision, "limit": 1}
            rows = []
            for _ in range(len(expected) + 1):
                page = await command(pager, "getConnectionGraph",
                                     "connectionGraphPage", **fields)
                assert page["revision"] == graph_revision and page["section"] == section
                assert len(page["rows"]) <= 1
                rows.extend(page["rows"])
                if "nextAfter" not in page:
                    break
                assert page["nextAfter"] == page["rows"][-1]
                fields["after"] = page["nextAfter"]
            else:
                raise AssertionError(f"Graph pagination did not finish for {section}")
            assert rows == expected
        stale = await command(pager, "getConnectionGraph", "status",
                              section="nodes", revision=(1 << 63) - 1)
        assert stale["message"] == "Connection graph revision changed. Restart pagination."
        for ws in (stream, pager):
            await command(ws, "unsubscribeConnectionGraph", "connectionGraphSubscription")
        added_topic = args.publish_topic + "_aux"
        publication = await command(
            pager, "advertise", "clientAdvertiseResult", channelId=42,
            topic=added_topic, encoding="protobuf", schemaName="autolink.examples.Chatter")
        assert publication["ok"]
        advertised = await receive(stream, lambda value: operation("advertise")(value)
                                   and any(row["topic"] == added_topic for row in value["channels"]))
        channel_id = next(row["id"] for row in advertised["channels"]
                          if row["topic"] == added_topic)
        try:
            await command(pager, "subscribeConnectionGraph",
                          "connectionGraphSubscription", paged=True)

            async def read_current_graph():
                while True:
                    request = {"op": "getConnectionGraph", "id": "reopened-graph",
                               "section": "publishedTopics"}
                    await pager.send(json.dumps(request))
                    page = await receive(pager, lambda value: isinstance(value, dict)
                                         and value.get("id") == request["id"])
                    if page["op"] == "connectionGraphPage":
                        assert any(row[0] == added_topic for row in page["rows"]), page
                        assert page["revision"] > graph_revision
                        return
                    assert page["message"] == "Connection graph snapshot is pending"
                    await asyncio.sleep(0.02)

            await asyncio.wait_for(read_current_graph(), timeout=3)
        finally:
            await command(pager, "unsubscribeConnectionGraph", "connectionGraphSubscription")
            await command(pager, "unadvertise", "clientUnadvertiseResult", channelId=42)
            await receive(stream, lambda value: operation("unadvertise")(value)
                          and channel_id in value["channelIds"])


async def check_graph_backpressure(args):
    endpoint = urlsplit(args.url)
    options = websocket_options(args)
    topic = args.publish_topic + "_aux"
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as receiver:
        receiver.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 128 * 1024)
        receiver.setblocking(False)
        await asyncio.get_running_loop().sock_connect(receiver, (endpoint.hostname, endpoint.port))
        async with (
            websockets.connect(args.url, sock=receiver, ping_interval=None, **options) as slow,
            websockets.connect(args.url, **options) as observer,
            websockets.connect(args.url, **options) as writer,
        ):
            for consumer in (slow, observer):
                info = await receive(consumer, operation("serverInfo"))
                assert "subscriptionLatestOnly" in info["capabilities"]
                if consumer is slow:
                    advertised = await receive(
                        slow, lambda msg: operation("advertise")(msg)
                        and any(row["topic"] == args.topic for row in msg["channels"]))
                    channel_id = next(row["id"] for row in advertised["channels"]
                                      if row["topic"] == args.topic)
                await command(consumer, "subscribeConnectionGraph",
                              "connectionGraphSubscription", delta=True)
                assert (await receive(consumer, operation("connectionGraphUpdate")))["snapshot"]

            def describes_topic(update, present):
                if not operation("connectionGraphUpdate")(update):
                    return False
                publishers = next((row["publisherIds"] for row in update["publishedTopics"]
                                   if row["name"] == topic), None)
                if present:
                    return bool(publishers)
                return (publishers == [] or topic in update["removedTopics"]
                        or (update["snapshot"] and not publishers))

            def clock_frame(value):
                return isinstance(value, bytes) and len(value) == 9 and value[0] == 2

            async def wait_for_send():
                while True:
                    try:
                        assert receiver.recv(1, socket.MSG_PEEK)
                        return
                    except BlockingIOError:
                        await asyncio.sleep(0.01)

            slow.transport.pause_reading()
            try:
                await slow.send(json.dumps({
                    "op": "fetchAsset", "uri": "package://fixture_package/meshes/large.bin",
                    "encoding": "binary", "requestId": 596,
                    "offset": 0, "length": 8 * 1024 * 1024,
                }))
                await asyncio.wait_for(wait_for_send(), timeout=2)
                for request_id in range(40):
                    await slow.send(json.dumps({"op": "getDiagnostics", "id": request_id}))
                await slow.send(json.dumps({
                    "op": "subscribe", "id": "slow-subscribe", "subscriptions": [
                        {"id": 63, "channelId": channel_id, "latestOnly": True},
                    ],
                }))
                publication = await command(
                    writer, "advertise", "clientAdvertiseResult", channelId=41,
                    topic=topic, encoding="protobuf", schemaName="autolink.examples.Chatter")
                assert publication["ok"]
                added = await receive(observer, lambda value: describes_topic(value, True))
                removal = await command(writer, "unadvertise",
                                        "clientUnadvertiseResult", channelId=41)
                assert removal["ok"]
                removed = await receive(observer, lambda value: describes_topic(value, False)
                                        and value["revision"] > added["revision"])
                for _ in range(3):
                    observed_clock = await receive(observer, clock_frame)
            finally:
                slow.transport.resume_reading()

            asset = await receive(slow, lambda value: isinstance(value, bytes)
                                  and value and value[0] == 4)
            assert struct.unpack_from("<BIBI", asset) == (4, 596, 0, 0)
            assert len(asset) == 10 + 8 * 1024 * 1024
            first = await receive(slow, lambda value: topic_frame(value)
                                  or (operation("subscribeResult")(value)
                                      and value.get("id") == "slow-subscribe"))
            assert operation("subscribeResult")(first) and first["ok"], (
                "control burst let a new subscription's data overtake its acknowledgment"
            )
            latest = await receive(slow, operation("connectionGraphUpdate"))
            assert latest["snapshot"] and latest["revision"] >= removed["revision"]
            assert not any(row["name"] == topic and row["publisherIds"]
                           for row in latest["publishedTopics"])
            latest_clock = await receive(slow, clock_frame)
            assert struct.unpack_from("<Q", latest_clock, 1)[0] >= struct.unpack_from(
                "<Q", observed_clock, 1)[0]
            sample = await receive(slow, topic_frame)
            assert struct.unpack_from("<I", sample, 1)[0] == 63
            diagnostics = await command(slow, "getDiagnostics", "diagnostics")
            assert diagnostics["graphFramesCoalesced"] >= 1
            assert diagnostics["graphRetryBytes"] == 0
            assert diagnostics["clockFramesCoalesced"] >= 2
            assert diagnostics["topicFramesCoalesced"] >= 1
            assert diagnostics["queuedDataFrames"] <= 2
            publication = await command(
                writer, "advertise", "clientAdvertiseResult", channelId=41,
                topic=topic, encoding="protobuf", schemaName="autolink.examples.Chatter")
            assert publication["ok"]
            next_update = await receive(slow, lambda value: describes_topic(value, True))
            assert not next_update["snapshot"]
            assert next_update["baseRevision"] == latest["revision"]


async def check_asset_response_backpressure(args):
    endpoint = urlsplit(args.url)
    options = websocket_options(args)
    uri = "package://fixture_package/meshes/large.bin"
    size = 8 * 1024 * 1024
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as receiver:
        receiver.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 128 * 1024)
        receiver.setblocking(False)
        await asyncio.get_running_loop().sock_connect(receiver, (endpoint.hostname, endpoint.port))
        async with (
            websockets.connect(args.url, sock=receiver, ping_interval=None, **options) as slow,
            websockets.connect(args.url, **options) as peer,
        ):
            info = await receive(slow, operation("serverInfo"))
            assert "assetResponseBackpressure" in info["capabilities"]
            before = await command(peer, "getDiagnostics", "diagnostics")
            slow.transport.pause_reading()
            try:
                for request_id in range(200, 204):
                    await slow.send(json.dumps({
                        "op": "fetchAsset", "uri": uri, "encoding": "binary",
                        "requestId": request_id, "offset": 0, "length": size,
                    }))
                async def wait_for_backpressure():
                    while True:
                        diagnostics = await command(peer, "getDiagnostics", "diagnostics")
                        if diagnostics["assetResponsesBackpressured"] > before["assetResponsesBackpressured"]:
                            assert diagnostics["activeClients"] == before["activeClients"]
                            return
                        await asyncio.sleep(0.02)

                await asyncio.wait_for(wait_for_backpressure(), timeout=2)
            finally:
                slow.transport.resume_reading()

            for request_id in range(200, 204):
                frame = await receive(slow, lambda value: isinstance(value, bytes)
                                      and len(value) >= 10 and value[0] == 4)
                _, response_id, status, error_size = struct.unpack_from("<BIBI", frame)
                assert response_id == request_id
                if request_id < 203:
                    assert status == 0 and error_size == 0 and len(frame) == size + 10
                else:
                    assert status == 1 and error_size == len(frame) - 10
                    assert frame[10:].startswith(b"Asset response queue is full.")
            retry = await command(slow, "fetchAsset", "fetchAssetResponse",
                                  uri=uri, offset=0, length=1)
            assert retry["ok"]


async def check_stalled_write(args):
    endpoint = urlsplit(args.url)
    options = websocket_options(args)
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as receiver:
        receiver.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        receiver.setblocking(False)
        await asyncio.get_running_loop().sock_connect(receiver, (endpoint.hostname, endpoint.port))
        async with (
            websockets.connect(args.url, sock=receiver, ping_interval=None, **options) as slow,
            websockets.connect(args.url, **options) as peer,
        ):
            await receive(slow, operation("serverInfo"))
            before = await command(peer, "getDiagnostics", "diagnostics")
            assert before["activeClients"] == 2
            slow.transport.pause_reading()
            try:
                await slow.send(json.dumps({
                    "op": "fetchAsset", "uri": "package://fixture_package/meshes/large.bin",
                    "encoding": "binary", "requestId": 95,
                    "offset": 0, "length": 8 * 1024 * 1024,
                }))
                await command(peer, "listServices", "serviceCatalog")

                async def wait_for_failed_write():
                    while True:
                        meter = await command(peer, "getDiagnostics", "diagnostics")
                        if meter["failedFrameWrites"] > before["failedFrameWrites"]:
                            assert meter["activeClients"] == 1
                            return
                        await asyncio.sleep(0.05)

                await asyncio.wait_for(wait_for_failed_write(), timeout=6)
            finally:
                slow.transport.resume_reading()
            await asyncio.wait_for(slow.wait_closed(), timeout=5)
            assert slow.close_code == 1006


async def check_server_shutdown(args, process):
    async with websockets.connect(args.url, **websocket_options(args)) as ws:
        await receive(ws, operation("serverInfo"))
        await asyncio.to_thread(stop_process, process)
        await asyncio.wait_for(ws.wait_closed(), timeout=5)
        assert ws.close_code == 1001, ws.close_code
        assert process.returncode == 0, process.returncode


async def check_message_size_limits(args):
    chunk = "x" * (128 * 1024)
    for label, message in (
        ("single text frame", chunk + chunk + "x"),
        ("reassembled text message", [chunk, chunk, "x"]),
    ):
        async with websockets.connect(args.url, **websocket_options(args)) as ws:
            await receive(ws, operation("serverInfo"))
            try:
                await ws.send(message)
            except ConnectionClosed:
                pass
            await asyncio.wait_for(ws.wait_closed(), timeout=5)
            assert ws.close_code == 1009, (label, ws.close_code)


async def run_fixture(build_dir, tls_certificate, tls_ca, bridge_executable=None):
    build = Path(build_dir).resolve()
    root = Path(__file__).resolve().parents[1]
    fixture = build / "bin/examples/autolink_example_bridge_fixture"
    bridge = Path(bridge_executable).resolve() if bridge_executable else build / "bin/autolink_bridge"
    for binary in (fixture, bridge):
        if not binary.is_file() or not os.access(binary, os.X_OK):
            raise SystemExit(f"Missing existing executable: {binary}")

    prefix = "bridge_fixture_" + uuid4().hex[:12]
    topic_prefix = "/" + prefix
    topic_pattern = re.escape(topic_prefix)
    origin = "http://127.0.0.1:3000"
    send_limit = 4096
    env = dict(os.environ, AUTOLINK_TOPOLOGY_BACKEND="local")
    env.setdefault("AUTOLINK_PATH", str(root / "autolink"))
    env["LD_LIBRARY_PATH"] = os.pathsep.join(
        part for part in (str(build / "lib"), env.get("LD_LIBRARY_PATH")) if part)
    with tempfile.TemporaryDirectory(prefix="autolink_bridge_smoke_") as temporary:
        work = Path(temporary)
        token = work / "token"
        token.write_text(uuid4().hex + "~/\n")
        asset_root = work / "assets"
        asset_root.mkdir()
        asset = asset_root / "allowed.bin"
        asset.write_bytes(bytes(range(256)))
        (asset_root / "excluded.bin").write_bytes(b"excluded fixture")
        package_dir = asset_root / "fixture_package/meshes"
        package_dir.mkdir(parents=True)
        package_asset = package_dir / "model.bin"
        package_asset.write_bytes(b"package resource fixture")
        with (package_dir / "large.bin").open("wb") as handle:
            handle.seek(8 * 1024 * 1024)
            handle.write(b"tail")
        outside = work / "outside.bin"
        outside.write_bytes(b"outside the resource root")
        (package_dir / "linked.bin").symlink_to(outside)
        fixture_log, server_log = work / "fixture.log", work / "bridge.log"
        json_log = work / "bridge-json.log"
        port = loopback_port()
        try:
            with ExitStack() as stack:
                publisher = launch(stack, [str(fixture), prefix], fixture_log, env)
                await wait_ready(publisher, fixture_log, "Bridge fixture ready")
                command_line = [
                    str(bridge), "--host", "127.0.0.1", "--port", str(port),
                    "--topic-whitelist", topic_pattern + "/(telemetry|incoming|incoming_aux|uploaded|raw)",
                    "--topic-whitelist", "/autolink/rosout",
                    "--topic-whitelist", topic_pattern + "/__parameter_events",
                    "--allow-raw-topics",
                    "--allow-raw-publish",
                    "--service-whitelist", re.escape(prefix) + "/convert",
                    "--call-service-whitelist", re.escape(prefix) + "/(convert|quick)",
                    "--service-threads", "2",
                    "--client-topic-whitelist", topic_pattern + "/(incoming|incoming_aux|uploaded|raw)",
                    "--client-topic-whitelist", topic_pattern + "/__parameter_events",
                    "--parameter-whitelist",
                    re.escape(prefix)
                    + "/(fixture_value|fixture_large|remove_service|restart_service|fixture_precision|fixture_page_[0-4])",
                    "--parameter-whitelist", re.escape(prefix) + "_legacy/slow_value",
                    "--parameter-whitelist", re.escape(prefix) + "/nested/value",
                    "--allow-parameter-write", "--asset-root", str(asset_root),
                    "--asset-uri-allowlist", r"asset://allowed[.]bin",
                    "--asset-uri-allowlist", r"package://fixture_package/meshes/.*[.]bin",
                    "--auth-token-file", str(token), "--allowed-origin", origin,
                    "--publish-time", "--prioritize-control",
                    "--send-buffer-limit", str(send_limit),
                    "--send-timeout-ms", "4000",
                ]
                if tls_certificate:
                    command_line += ["--tls-certificate", str(Path(tls_certificate).resolve()),
                                     "--allow-browser-token"]
                server = launch(stack, command_line, server_log, env)
                await wait_ready(server, server_log, "Autolink bridge listening on")
                scheme = "wss" if tls_certificate else "ws"
                args = argparse.Namespace(
                    build_dir=build,
                    url=f"{scheme}://127.0.0.1:{port}/", topic=topic_prefix + "/telemetry",
                    origin=origin, token_file=token, tls_ca=tls_ca,
                    service=prefix + "/convert", binary_service=True,
                    request=json.dumps({"requestKey": "73", "label": "fixture"}),
                    expect_response=json.dumps({"copiedKey": "73", "echoedLabel": "Zml4dHVyZQ=="}),
                    parameter=prefix + "/fixture_value", set_value="12",
                    large_parameter=prefix + "/fixture_large",
                    remove_service_parameter=prefix + "/remove_service",
                    asset=("asset://allowed.bin", asset), asset_denied="asset://excluded.bin",
                    package_asset=("package://fixture_package/meshes/model.bin", package_asset),
                    publish_topic=topic_prefix + "/incoming",
                    publish_value=json.dumps({"seq": "654321",
                                              "content": base64.b64encode(bytes(range(256))).decode("ascii")}),
                    expect_publish_echo=True,
                    fixture_send_limit=send_limit,
                    fixture_browser_token=bool(tls_certificate),
                )
                await check_message_size_limits(args)
                await check_stalled_write(args)
                await check_asset_response_backpressure(args)
                await check_graph_pages(args)
                await check_graph_backpressure(args)
                await check(args)
                await check_rosout(args, prefix)
                await check_raw_topic(args, topic_prefix)
                await check_native_parameter_events(args, topic_prefix)
                await check_service_restart(args)
                await check_parameter_precision(args, prefix)
                await check_parameter_update_pages(args, prefix)
                await check_nested_parameter_routes(args, prefix)
                await check_parameter_poll_isolation(args, prefix)
                await check_service_control_isolation(args)
                await check_control_round_robin(args)
                await check_inline_publication(args, topic_prefix)
                json_port = loopback_port()
                mock_conf_dir = work / "mock_runtime" / "conf"
                mock_conf_dir.mkdir(parents=True)
                config = (root / "autolink/conf/autolink.pb.conf").read_text()
                assert config.count("clock_mode: MODE_AUTOLINK") == 1
                (mock_conf_dir / "autolink.pb.conf").write_text(
                    config.replace("clock_mode: MODE_AUTOLINK", "clock_mode: MODE_MOCK"))
                mock_env = dict(env, AUTOLINK_PATH=str(mock_conf_dir.parent))
                json_command = [
                    str(bridge), "--host", "127.0.0.1", "--port", str(json_port),
                    "--encoding", "json", "--topic-whitelist", topic_pattern + "/(version_.*|raw)",
                    "--allow-raw-topics", "--capability", "rawTopics",
                    "--auth-token-file", str(token), "--allowed-origin", origin,
                    "--send-timeout-ms", "1500",
                    "--max-clients", "2",
                    "--publish-time", "--capability", "time",
                    "--capability", "clientPublish", "--client-topic-whitelist", "/clock",
                    "--capability", "parameters", "--allow-parameter-write",
                    "--parameter-whitelist", re.escape(args.parameter),
                ]
                if tls_certificate:
                    json_command += ["--tls-certificate", str(Path(tls_certificate).resolve())]
                with ExitStack() as json_stack:
                    json_server = launch(json_stack, json_command, json_log, mock_env)
                    await wait_ready(json_server, json_log, "Autolink bridge listening on")
                    json_args = argparse.Namespace(
                        **dict(vars(args), url=f"{scheme}://127.0.0.1:{json_port}/"))
                    await check_client_limit(json_args)
                    await asyncio.wait_for(check_json_schemas(json_args, topic_prefix), timeout=15)
                    await check_raw_topic(json_args, topic_prefix)
                await check_fixture_departure(args, publisher)
                await check_server_shutdown(args, server)
        except Exception:
            for log in (fixture_log, server_log, json_log):
                if log.is_file():
                    print(f"--- {log.name} ---")
                    print("\n".join(log.read_text(errors="replace").splitlines()[-40:]))
            raise


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("url", nargs="?")
    parser.add_argument("topic", nargs="?")
    parser.add_argument("--build-dir", help="Launch the bridge and fixture from existing CMake outputs")
    parser.add_argument("--measure-seconds", type=float, help="Sample a live topic for up to 300 seconds")
    parser.add_argument("--measure-clients", type=int, help="Concurrent measurement clients (default: 1)")
    parser.add_argument("--bridge-executable", help="Use an existing bridge binary with the --build-dir fixture")
    parser.add_argument("--tls-certificate", help="PEM certificate and key for the fixture listener")
    parser.add_argument("--tls-ca", help="Trust this certificate when connecting over WSS")
    parser.add_argument("--origin", help="Send an explicitly allowed browser Origin")
    parser.add_argument("--token-file", help="Bearer token file for an authenticated server")
    parser.add_argument("--service", help="Call a test-only service by name")
    parser.add_argument("--request", default="{}", help="JSON request for --service")
    parser.add_argument("--expect-response", help="Expected JSON response for --service")
    parser.add_argument("--binary-service", action="store_true", help="Use binary RPC for --service")
    parser.add_argument("--parameter", help="Read and watch one parameter as node/name")
    parser.add_argument("--set-value", help="JSON value to write to the test parameter and restore")
    parser.add_argument("--asset", nargs=2, metavar=("URI", "FILE"), help="Compare a served asset to a local fixture")
    parser.add_argument("--asset-denied", help="Existing asset URI excluded by the allowlist")
    parser.add_argument("--publish-topic", help="Publish once to a disposable topic using the fixture type")
    parser.add_argument("--publish-value", default="{}", help="JSON message for --publish-topic")
    parser.add_argument("--expect-publish-echo", action="store_true",
                        help="Verify the publisher's payload is echoed on the observed topic")
    options = parser.parse_args()
    if options.measure_clients is not None and (options.measure_seconds is None or
                                                not 1 <= options.measure_clients <= 64):
        parser.error("--measure-clients requires --measure-seconds and a value from 1 to 64")
    if options.measure_seconds is not None:
        if not 0 < options.measure_seconds <= 300:
            parser.error("--measure-seconds must be greater than 0 and at most 300")
        if not options.url or not options.topic or any((options.build_dir, options.bridge_executable,
                                                        options.tls_certificate)):
            parser.error("measurement requires a running bridge URL and topic")
        print(json.dumps(asyncio.run(measure_topic(options)), ensure_ascii=False, indent=2))
        raise SystemExit(0)
    if options.build_dir:
        if options.url or options.topic:
            parser.error("--build-dir creates its own URL and topic")
        if bool(options.tls_certificate) != bool(options.tls_ca):
            parser.error("WSS fixture testing requires both --tls-certificate and --tls-ca")
        asyncio.run(run_fixture(options.build_dir, options.tls_certificate, options.tls_ca,
                                options.bridge_executable))
    else:
        if options.bridge_executable:
            parser.error("--bridge-executable requires --build-dir")
        if not options.url or not options.topic or options.tls_certificate:
            parser.error("pass URL and topic, or use --build-dir")
        asyncio.run(check(options))
    print("Autolink bridge smoke passed")
