# Copyright 2018, 2019 eQualit.ie, Inc.
# See LICENSE for other credits and copying information

# Integration tests for Ouinet - test for http communication offered through different transports and caches


from typing import List, Generator, Optional
import re
import string

import sys
import os
from os import remove, makedirs
from os.path import exists, join
from shutil import copyfile
from shutil import rmtree
from time import time
from math import floor

import tempfile
from multiprocessing import Process
import asyncio

# Making random requests not to rely on cache
import random

from urllib.parse import urlparse

import requests
import socket
from requests import Response
from requests import ReadTimeout

import logging
import pytest
import pytest_asyncio

from test_fixtures import TestFixtures
from test_http_server import spawn_http_server

from ouinet_process_controler import (
    OuinetI2PInjector,
    OuinetConfig,
    OuinetClient,
    OuinetBEP5CacheInjector,
    OuinetInjector,
    OuinetProcess,
)

IS_I2P_BUILD = OuinetInjector.has_i2p()
if IS_I2P_BUILD:
    print("this build has i2p enabled")
else:
    print("i2p is not enabled, testing without it")

def path_to_i2pd_executable() -> str:
    """Returns path to the i2pd executable"""
    return join(os.environ.get("OUINET_BUILD_DIR"), "i2pd")


DEFAULT_EXTERNAL_I2P_SAM_ENDPOINT = "127.0.0.1:7656"

# Pass these arguments to either the client or the injector binaries. At least
# one of the three arguments must be passed for the binary to start the I2P
# service.
# TODO: Currently the `-exe` and `-lib` will attempt to start the service on the
# default SAM port. This means that only one of the binaries can start the service
# and the others need to connect to it using the `-ext` option.
#
# We stick to `-lib` only: `-ext` would make processes share a SAM endpoint
# make several unrealitic shortcut optimizations possible, for example 
# skiping the real DHT lookup for the other party's LeaseSet (Java
# i2p already has this shortcut, i2pd does not yet).
I2P_SERVICE_ARGS= [
    # Attempt to connect to an external I2P service running SAM interface on
    # the given endpoint.
    # "--enable-i2p-service-ext", DEFAULT_EXTERNAL_I2P_SAM_ENDPOINT,
    # The binary will attempt to start the `i2pd` binary as a subprocess.
    # Ouinet must be compiled with WITH_I2PD_EXE for it to work.
    # "--enable-i2p-service-exe", path_to_i2pd_executable(),
    # The binary will attempt to start `i2pd` in the same process.
    # Ouinet must be compiled with WITH_I2PD_LIB for it to work.
    "--enable-i2p-service-lib", "true",
]

proc_list: List[OuinetProcess] = []


def safe_random_str(length) -> str:
    letters = string.ascii_lowercase
    return "".join(random.choice(letters) for i in range(length))


def get_nonloopback_ip() -> str:
    """Return a local IP which is not loopback.

    This is needed since injectors may block such requests for security
    reasons.
    """
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.connect(("192.0.2.1", 1))  # no actual traffic here
    ip = s.getsockname()[0]
    s.close()
    return ip


def get_status(frontend_port: int) -> object:
    response = requests.get(f"http://localhost:{frontend_port}/api/status")
    response.raise_for_status()
    return response.json()


async def wait_for_injector_peer_candidates(frontend_port: int) -> None:
    tries = 0
    maxtries = 20
    while True:
        print(f"waiting for peers: try {tries+1}/{maxtries}")
        status = get_status(frontend_port)
        if status["injector_ready"]:
            break
        peer_n = status["injector_peers_n"]
        tries += 1
        if tries >= maxtries:
            raise Exception(
                f"No peers after {maxtries} tries, aborting. Number of peers reported:",
                peer_n,
            )
        await asyncio.sleep(3)


def run_i2p_injector(args: List[str]) -> OuinetI2PInjector:
    argv = args.copy()
    argv.append("--allow-private-targets")
    injector = OuinetI2PInjector(
        OuinetConfig(
            app_name=TestFixtures.I2P_INJECTOR_NAME + "_i2p",
            timeout=TestFixtures.I2P_TRANSPORT_TIMEOUT,
            argv=argv,
            benchmark_regexes=[
                TestFixtures.I2P_TUNNEL_READY_REGEX,
                TestFixtures.I2P_SERVICE_READY_REGEX,
            ],
        )
    )
    injector.start()
    proc_list.append(injector)

    return injector


def run_i2p_injector_with_cache_pub_key(args) -> OuinetI2PInjector:
    argv = args.copy()
    argv.append("--allow-private-targets")

    injector = OuinetI2PInjector(
        OuinetConfig(
            app_name=TestFixtures.I2P_INJECTOR_NAME + "_i2p",
            timeout=TestFixtures.I2P_TRANSPORT_TIMEOUT,
            argv=argv,
            benchmark_regexes=[
                TestFixtures.BEP5_PUBK_ANNOUNCE_REGEX,
                TestFixtures.I2P_TUNNEL_READY_REGEX,
                TestFixtures.I2P_SERVICE_READY_REGEX,
            ],
        )
    )
    injector.start()
    proc_list.append(injector)

    return injector


def run_i2p_client(name, idx_key, args) -> OuinetClient:
    argv = args.copy()
    argv.append("--allow-private-targets")
    client = OuinetClient(
        OuinetConfig(
            app_name=name,
            # TODO: move/remove
            timeout=TestFixtures.I2P_TRANSPORT_TIMEOUT,
            argv=argv,
            benchmark_regexes=[
                TestFixtures.I2P_TUNNEL_READY_REGEX,
                TestFixtures.I2P_SERVICE_READY_REGEX,
            ],
        )
    )
    client.start()
    proc_list.append(client)

    return client


def run_i2p_bep5_client(
    name,
    idx_key,
    args,
    deferred_i2p_tunneller_ready,
    deferred_i2p_client_finished_reading,
) -> OuinetClient:
    client = OuinetClient(
        OuinetConfig(
            name,
            TestFixtures.I2P_TRANSPORT_TIMEOUT,
            args,
            benchmark_regexes=[
                TestFixtures.I2P_TUNNEL_READY_REGEX,
                TestFixtures.I2P_CLIENT_FINISHED_READING_REGEX,
            ],
        ),
    )
    client.start()
    proc_list.append(client)

    return client


def run_tcp_injector(args) -> OuinetBEP5CacheInjector:
    argv = args.copy()
    argv.append("--allow-private-targets")
    argv.extend(["--log-level", "SILLY"])

    # BEP5 is our default injector
    injector = OuinetBEP5CacheInjector(
        OuinetConfig(
            app_name=TestFixtures.TCP_INJECTOR_NAME + "_tcp",
            timeout=TestFixtures.TCP_TRANSPORT_TIMEOUT,
            argv=argv,
            # TODO: move it to the class itself
            benchmark_regexes=[
                TestFixtures.BEP5_PUBK_ANNOUNCE_REGEX,
                TestFixtures.TCP_INJECTOR_PORT_READY_REGEX,
                TestFixtures.BEP5_REQUEST_CACHED_REGEX,
            ],
        ),
    )
    injector.start()
    proc_list.append(injector)

    return injector


def run_tcp_client(name, args) -> OuinetClient:
    argv = args.copy()
    argv.append("--allow-private-targets")
    client = OuinetClient(
        OuinetConfig(
            name,
            TestFixtures.TCP_TRANSPORT_TIMEOUT,
            argv,
            benchmark_regexes=[
                TestFixtures.TCP_CLIENT_PORT_READY_REGEX,
                TestFixtures.TCP_CLIENT_DISCOVERY_START,
                TestFixtures.CACHE_CLIENT_REQUEST_STORED_REGEX,
                TestFixtures.CACHE_CLIENT_I2P_REQUEST_SERVED,
                TestFixtures.FRESH_SUCCESS_REGEX,
                TestFixtures.DHT_INITIALIZED_REGEX,
                TestFixtures.DHT_CONTACTS_STORED_REGEX,
                TestFixtures.RESPONSE_RECEIVED_FROM_CACHE,
                TestFixtures.CACHE_CLIENT_PEER_FOUND,
                TestFixtures.I2P_TUNNEL_READY_REGEX,
                TestFixtures.I2P_SERVICE_READY_REGEX,
                TestFixtures.BEP3_ANNOUNCER_READY_REGEX,
                TestFixtures.BEP3_HANDSHAKE_DONE_REGEX,
                TestFixtures.BEP3_ANNOUNCE_SUCCESS_REGEX,
                TestFixtures.I2P_ANNOUNCER_ANNOUNCED_REGEX,
            ],
        ),
    )
    client.start()
    proc_list.append(client)

    return client


async def try_fetch_over_i2p(content) -> Response:
    errors: List[Exception] = []
    for i in range(0, TestFixtures.MAX_NO_OF_TRIAL_I2P_REQUESTS):
        print("request attempt no " + str(i + 1) + "...")
        try:
            response = await request_echo(TestFixtures.I2P_CLIENT["port"], content, TestFixtures.PUBLIC_INJECTOR_I2P_ROUTE)
            assert_ok(response, content)
            return response
        except Exception as e:
            errors.append(e)
            print("request attempt no " + str(i + 1) + " failed. with" + str(e))
            await asyncio.sleep(TestFixtures.I2P_TUNNEL_HEALING_PERIOD)
    raise IOError("failed to retrieve from I2P", errors)


async def try_fetch_bytes_over_i2p(size: int) -> Response:
    errors = []

    for i in range(0, TestFixtures.MAX_NO_OF_TRIAL_I2P_REQUESTS):
        try:
            print("request attempt no " + str(i + 1) + "...")

            request_start = time()
            response = await request_sized_content(TestFixtures.I2P_CLIENT["port"], size, None, TestFixtures.PUBLIC_INJECTOR_I2P_ROUTE)
            response.raise_for_status()

            print(
                "Retrieving %.3e bytes through I2P tunnel took %f seconds."
                % (size, time() - request_start)
            )
            if i == 0:
                print("Repeating speed test for more accurate speed test result...")
                continue

            return response

        except Exception as e:
            errors.append(e)
            print(
                f"Request attempt no {i + 1} failed. with code {response.status_code}"
            )
            await asyncio.sleep(TestFixtures.I2P_TUNNEL_HEALING_PERIOD)

    raise IOError("All attempts to fetch a sized request failed: ", errors)


async def wait_for_benchmark(process: OuinetProcess, benchmark: str) -> re.Match[str]:
    start = time()
    while process.callbacks[benchmark] is None:
        print("waiting for", process.name(), benchmark, "-", floor(time() - start), "s", end="\r")
        await asyncio.sleep(1)
    print("successfully waited for", process.name(), benchmark, "\n\n")
    return process.callbacks[benchmark]


async def request_sized_content(port, content_size, nonce: Optional[str] = None, header = {}) -> Response:
    """
    Send a get request to request the test server to send a random content of a
    specific size. `nonce`, if provided, is appended as an ignored query
    parameter so callers can force a unique cache key per test run (avoiding
    stale announces from previous runs pointing at peers that no longer serve
    this URL).
    """
    url = "http://%s:%d/?content_size=%s" % (
        get_nonloopback_ip(),
        TestFixtures.TEST_HTTP_SERVER_PORT,
        str(content_size),
    )
    if nonce is not None:
        url += "&nonce=" + nonce
    return await request_url(port, url, header)


async def request_echo(proxy_port, echo_content, headers = {}) -> Response:
    """
    Send a get request to request the test server to echo the content.
    Runs in a thread to avoid blocking the event loop so logs are visible.
    """
    url = "http://%s:%d/?content=%s" % (
        get_nonloopback_ip(),
        TestFixtures.TEST_HTTP_SERVER_PORT,
        echo_content,
    )
    return await request_url(proxy_port, url, headers)


async def request_url(port, url, headers = {}) -> Response:
    proxies = {"http": f"http://127.0.0.1:{port}"}
    host = urlparse(url).hostname
    headers["X-Ouinet-Group"] = host
    print("sending request to", url, " ", proxies)
    try:
        timeout = None
        response = await asyncio.to_thread(requests.get, url, proxies=proxies, headers=headers, timeout=timeout)
    except ReadTimeout:
        raise IOError(
            f"Client has took more than {timeout} seconds to respond. It is possible that the client is having a problem but does not report it via http codes."
        )

    return response


async def wait_for_dht_ready(client):
    await wait_for_benchmark(client, TestFixtures.TCP_CLIENT_PORT_READY_REGEX)

    print("[WARNING] Waiting for DHT to initialize, this can take 1-5 minutes")
    timestamp = time()
    await wait_for_benchmark(client, TestFixtures.DHT_INITIALIZED_REGEX)
    print(
        "[INFO] for DHT to get a WAN endpoint it took: ", time() - timestamp, "seconds"
    )

    # For some reason this message is no longer emitted but it does not
    # affect the overall success, possibly something to be done in mainline_dht.cpp
    # await wait_for_benchmark(client, TestFixtures.DHT_CONTACTS_STORED_REGEX)


def assert_ok(response: Response, content: Optional[str] = None):
    assert response.status_code == 200
    assertEquals(response.text, content)


# Compatibility functions, not needed in newer tests
def assertTrue(value):
    assert value


def assertEquals(x, y):
    assert x == y


@pytest.fixture()
def http_server() -> Generator[Process, None, None]:
    server = spawn_http_server(TestFixtures.TEST_HTTP_SERVER_PORT)

    yield server

    print("waiting for http server to terminate")
    server.terminate()
    server.join(timeout=2)
    print("http server terminated")


@pytest_asyncio.fixture(autouse=True)
def _all_dirs():
    all_dirs()


def all_dirs():
    """
    Broken out for non-pytest use
    """
    i2p_dir = join(TestFixtures.REPO_FOLDER_NAME, "i2p_client", "i2p")
    if not exists(i2p_dir):
        makedirs(i2p_dir)


@pytest_asyncio.fixture(autouse=True)
async def process_janitor():
    """
    This fixture is teardown-only, otherwise it forces too much async in code
    It is using repo janitor to make sure repos are cleaned after it and
    not before
    """
    yield
    await cleanup()


async def cleanup():
    """
    Broken out for non-pytest use
    """

    for cur_proc in proc_list:
        print("stopping process", cur_proc)
        await cur_proc.stop()

    print("Done, no processes left")
    proc_list.clear()

    # Cleaning up process files
    # After processes quit so that they do not write anything
    repofolder = TestFixtures.REPO_FOLDER_NAME
    i2pfolder = "i2p"

    import os
    if os.environ.get("OUINET_KEEP_REPOS"):
        print("OUINET_KEEP_REPOS set, skipping cleanup of", repofolder, "and", i2pfolder)
        return

    print("cleaning up the folder", repofolder)
    for folder in [repofolder, i2pfolder]:
        if exists(folder):
            rmtree(folder)
        assert not exists(folder)


@pytest.fixture()
def certificate_file() -> Generator[str, None, None]:
    with tempfile.NamedTemporaryFile() as file:
        file.write(TestFixtures.INJECTOR_CERTIFICATE.encode("utf-8"))
        TestFixtures.INJECTOR_CERT_PATH = file.name + ".pem"
        file.flush()
        # it will be deleted otherwise but we do not want it to be deleted yet
        copyfile(file.name, TestFixtures.INJECTOR_CERT_PATH)

    yield TestFixtures.INJECTOR_CERT_PATH

    # Now we will delete it
    if exists(TestFixtures.INJECTOR_CERT_PATH):
        remove(TestFixtures.INJECTOR_CERT_PATH)


@pytest.fixture()
def log():
    logging.basicConfig(
        stream=sys.stdout,
        format="%(asctime)s - %(name)s - %(levelname)s - %(message)s",
        level=TestFixtures.LOGGING_LEVEL,
    )


################# Tests #####################


@pytest.mark.timeout(TestFixtures.TCP_TRANSPORT_TIMEOUT)
@pytest.mark.asyncio
async def test_tcp_transport(certificate_file, http_server):
    """
    Starts an echoing http server, a injector and a client and send a unique http
    request to the echoing http server through the g client --tcp--> injector -> http server
    and make sure it gets the correct echo. The unique request makes sure that
    the response is from the http server and is not cached.
    """
    # It is client who will decide if there will be caching or not
    print("starting test")
    injector = run_tcp_injector(
        args=[
            "--listen-on-tcp",
            f"127.0.0.1:{TestFixtures.TCP_INJECTOR_PORT}",
        ]
    )

    # Wait for the injector to open port
    await wait_for_benchmark(injector, TestFixtures.TCP_INJECTOR_PORT_READY_REGEX)

    fe_port = TestFixtures.TCP_CLIENT["fe_port"]

    # Client
    client = run_tcp_client(
        name=TestFixtures.TCP_CLIENT["name"],
        args=[
            "--disable-origin-access",
            "--listen-on-tcp",
            f"127.0.0.1:{TestFixtures.TCP_CLIENT['port']}",
            "--front-end-ep",
            "127.0.0.1:" + str(fe_port),
            "--injector-ep",
            f"tcp:127.0.0.1:{TestFixtures.TCP_INJECTOR_PORT}",
        ],
    )

    # Wait for the client to open port
    await wait_for_benchmark(client, TestFixtures.TCP_CLIENT_PORT_READY_REGEX)

    # Check that status does not crash
    get_status(fe_port)

    # TODO: No need to randomize in this particular test.
    # One can make another test to check that unique addresses are not cached
    content = safe_random_str(TestFixtures.RESPONSE_LENGTH)
    response = await request_echo(TestFixtures.TCP_CLIENT["port"], content)

    assertEquals(response.status_code, 200)
    assertEquals(response.text, content)


async def get_cached_echo(
    port: int, content: str, retry_delay: float = 5, headers={}
) -> Response:
    """Fetch a cached echo response with retries.

    `retry_delay` is the wait between attempts.
    `headers` — additional HTTP headers to send (e.g.
    TestFixtures.DCACHE_I2P_ROUTE to force the BEP3/I2P transport instead of
    the default Bep5Http path).

    For BEP3-over-I2P tests we pass a longer delay of
   `TestFixtures.I2P_TUNNEL_HEALING_PERIOD` (each request_echo blocks
    with timeout=None until the cache fetch succeeds or fails, so a retry
    only fires after the previous attempt has fully completed;
    """
    for i in range(0, TestFixtures.MAX_NO_OF_TRIAL_CACHE_REQUESTS):
        try:
            print(f"get_cached_echo attempt {i + 1}...")
            response = await request_echo(port, content, headers)
            if response.status_code == 200:
                assertEquals(response.text, content)
                return response
            print(f"get_cached_echo: got status {response.status_code}, retrying...")
        except Exception as e:
            print(f"get_cached_echo: {e}, retrying...")
        await asyncio.sleep(retry_delay)

    raise AssertionError(
        f"Failed to get cached response after {TestFixtures.MAX_NO_OF_TRIAL_CACHE_REQUESTS} attempts"
    )


async def get_cached_sized_content(
    port: int,
    expected_body: bytes,
    nonce: str,
    retry_delay: float = 5,
    headers={},
) -> Response:
    """Fetch a cached sized-content response with retries, comparing bytes.

    The sized-content endpoint (?content_size=N) returns N random bytes on the
    origin path; on the cache path it must return the same bytes originally
    stored. `expected_body` is the payload captured on the priming call, and
    `nonce` must match the value used when priming so the URL (and therefore
    the cache key) is identical.

    `retry_delay` is the wait between attempts.
    `headers` — additional HTTP headers to send (e.g.
    TestFixtures.DCACHE_I2P_ROUTE to force the BEP3/I2P transport instead of
    the default Bep5Http path).
    """
    content_size = len(expected_body)
    for i in range(0, TestFixtures.MAX_NO_OF_TRIAL_CACHE_REQUESTS):
        try:
            print(f"get_cached_sized_content attempt {i + 1}... size={content_size}")
            response = await request_sized_content(port, content_size, nonce, headers)
            if response.status_code == 200:
                assertEquals(response.content, expected_body)
                return response
            print(
                f"get_cached_sized_content: got status {response.status_code}, retrying..."
            )
        except Exception as e:
            print(f"get_cached_sized_content: {e}, retrying...")
        await asyncio.sleep(retry_delay)

    raise AssertionError(
        f"Failed to get cached sized response after {TestFixtures.MAX_NO_OF_TRIAL_CACHE_REQUESTS} attempts"
    )


@pytest.mark.timeout(TestFixtures.BEP5_CACHE_TIMEOUT)
@pytest.mark.asyncio
@pytest.mark.parametrize("content_length", [TestFixtures.RESPONSE_LENGTH, TestFixtures.MULTI_BLOCK_RESPONSE_LENGTH])
async def test_tcp_cache(certificate_file, http_server, content_length):
    """
    Starts an echoing http server, a injector and a two clients and client1 send a unique http
    request to the echoing http server through the g client --tcp--> injector -> http server
    and make sure it gets the correct echo. The test waits for the response to be cached.
    Then the second client request the same request makes sure that
    the response is served from cache.

    Parametrized over content_length to cover both a small single-chunk payload
    and a >64KB payload that spans multiple cache chunks — reproduces the
    known multi-block cache bug when content exceeds one 65536-byte block.
    """
    banner = (
        "\n" + "*" * 78
        + f"\n*** test_tcp_cache: content_length = {content_length} bytes"
        + "\n" + "*" * 78 + "\n"
    )
    print(banner)
    logging.info(banner)
    # Injector (caching by default)
    injector = run_tcp_injector(
        ["--listen-on-tcp", "127.0.0.1:" + str(TestFixtures.TCP_INJECTOR_PORT)],
    )
    await wait_for_benchmark(injector, TestFixtures.TCP_INJECTOR_PORT_READY_REGEX)

    # Wait for the injector to have a key
    await wait_for_benchmark(injector, TestFixtures.BEP5_PUBK_ANNOUNCE_REGEX)
    index_key = injector.get_index_key()
    assert len(index_key) > 0

    ## Client, use only Injector mechanism
    client = run_tcp_client(
        name=TestFixtures.CACHE_CLIENT[0]["name"],
        args=[
            "--cache-type",
            "bep5-http",
            "--cache-http-public-key",
            str(index_key),
            "--disable-origin-access",
            "--disable-proxy-access",
            "--listen-on-tcp",
            "127.0.0.1:" + str(TestFixtures.CACHE_CLIENT[0]["port"]),
            "--front-end-ep",
            "127.0.0.1:" + str(TestFixtures.CACHE_CLIENT[0]["fe_port"]),
            "--injector-ep",
            "tcp:127.0.0.1:" + str(TestFixtures.TCP_INJECTOR_PORT),
        ],
    )

    # Wait for the client to open the port
    await wait_for_benchmark(client, TestFixtures.TCP_CLIENT_PORT_READY_REGEX)

    # For small content, use the echo endpoint (content in URL — inherently
    # unique per run). For large content, use the sized-content endpoint plus
    # a random nonce to force a unique URL per run so we don't hit stale
    # tracker announces pointing at peers from prior runs.
    use_sized = content_length > 4096
    if use_sized:
        sized_nonce = safe_random_str(16)
        response = await request_sized_content(
            TestFixtures.CACHE_CLIENT[0]["port"], content_length, sized_nonce
        )
        assertEquals(response.status_code, 200)
        expected_body = response.content
        assertEquals(len(expected_body), content_length)
    else:
        content = safe_random_str(content_length)
        response = await request_echo(TestFixtures.CACHE_CLIENT[0]["port"], content)
        assertEquals(response.status_code, 200)
        assertEquals(response.text, content)

    # Shut injector down to ensure it does not seed content to the cache client
    await injector.stop()

    # Now waiting for client to annouce caching the response
    await wait_for_benchmark(client, TestFixtures.CACHE_CLIENT_REQUEST_STORED_REGEX)

    # Start cache client which supposed to read the response from cache, use only Cache mechanism
    cache_client = run_tcp_client(
        TestFixtures.CACHE_CLIENT[1]["name"],
        args=[
            "--cache-type",
            "bep5-http",
            "--cache-http-public-key",
            str(index_key),
            "--disable-origin-access",
            "--disable-proxy-access",
            "--listen-on-tcp",
            "127.0.0.1:" + str(TestFixtures.CACHE_CLIENT[1]["port"]),
            "--front-end-ep",
            "127.0.0.1:" + str(TestFixtures.CACHE_CLIENT[1]["fe_port"]),
        ],
    )
    # Make sure that the client2 is ready to access the cache
    await wait_for_dht_ready(cache_client)
    # Make sure client2 found client1 as a peer
    await wait_for_benchmark(cache_client, TestFixtures.CACHE_CLIENT_PEER_FOUND)
    # Make sure client1 found client2 as a peer
    await wait_for_benchmark(client, TestFixtures.CACHE_CLIENT_PEER_FOUND)

    # Now request the same page from second client
    if use_sized:
        response = await get_cached_sized_content(
            TestFixtures.CACHE_CLIENT[1]["port"], expected_body, sized_nonce
        )
    else:
        response = await get_cached_echo(TestFixtures.CACHE_CLIENT[1]["port"], content)

    # # make sure it was served from cache
    assert response.headers['X-Ouinet-Source'] == 'dist-cache'


@pytest.mark.skip(reason="TODO: injectors for this protocol version have not yet been deployed")
@pytest.mark.timeout(TestFixtures.BEP5_CACHE_TIMEOUT)
@pytest.mark.asyncio
async def test_example_mainline_dht(http_server, certificate_file):
    """
    A test to reach example.org without using our own injector
    """

    # Client
    client_port = TestFixtures.TCP_CLIENT["port"]
    frontend_port = TestFixtures.TCP_CLIENT["fe_port"]
    client = run_tcp_client(
        name=TestFixtures.TCP_CLIENT["name"],
        args=[
            "--disable-origin-access",
            "--cache-type=bep5-http",
            f"--cache-http-public-key={TestFixtures.MAINNET_INJECTOR_HASH}",
            "--listen-on-tcp",
            f"127.0.0.1:{client_port}",
            "--front-end-ep",
            f"127.0.0.1:{frontend_port}",
            "--injector-credentials",
            "ouinet:160d79874a52c2cbcdec58db1a8160a9",
            "--injector-tls-cert-file",
            TestFixtures.INJECTOR_CERT_PATH,
        ],
    )
    await wait_for_dht_ready(client)
    # Peer candidates will necessarily be after DHT storing contacts
    await wait_for_injector_peer_candidates(frontend_port)

    response = await request_url(client_port, "http://example.org")

    if not response.status_code == 200:
        raise Exception(
            response.status_code, response.reason, response.text, response.request
        )

    # Confirm that it was fresh
    await wait_for_benchmark(client, TestFixtures.FRESH_SUCCESS_REGEX)


@pytest.mark.skipif(
    not IS_I2P_BUILD, reason="skipping i2p because this build has no i2p"
)
@pytest.mark.parametrize("size_of_transported_blob", [None, 1024, 1024 * 1024])
@pytest.mark.timeout(TestFixtures.I2P_TRANSPORT_TIMEOUT)
@pytest.mark.asyncio
async def test_i2p_transport(size_of_transported_blob, http_server) -> None:
    """
    Starts an echoing http server, an injector and a client and send a unique http
    request to the echoing http server through the client --i2p--> injector -> http server
    and make sure it gets the correct echo. The unique request makes sure that
    the response is from the http server and is not cached.
    """
    # injector events
    i2pinjector = run_i2p_injector(
        args=[
            "--listen-on-i2p", "true",
            *I2P_SERVICE_ARGS,
            "--managed-i2pd-sam-port", str(TestFixtures.I2P_INJECTOR_SAM_PORT),
            "--i2p-hops-per-tunnel", str(TestFixtures.I2P_FAST_TUNNEL_HOP_COUNT),
            "--log-level", "DEBUG",
        ]
    )  # "--disable-cache"

    # wait for the I2P service to become available
    await wait_for_benchmark(i2pinjector, TestFixtures.I2P_SERVICE_READY_REGEX)

    # wait for the injector session to be created
    injector_i2p_public_id = (await wait_for_benchmark(i2pinjector, TestFixtures.I2P_TUNNEL_READY_REGEX)).group(1)
    assert injector_i2p_public_id

    # Wait so the injector id gets advertised on the DHT
    # TODO: Consider waiting for a debug line instead of period
    print(
        "waiting "
        + str(TestFixtures.I2P_DHT_ADVERTIZE_WAIT_PERIOD)
        + " secs for the tunnel to get advertised on the DHT..."
    )
    await asyncio.sleep(TestFixtures.I2P_DHT_ADVERTIZE_WAIT_PERIOD)

    # client
    # use only Proxy or Injector mechanisms
    client = run_i2p_client(
        name=TestFixtures.I2P_CLIENT["name"],
        idx_key=None,
        args=[
            "--disable-origin-access",
            "--listen-on-tcp",
            "127.0.0.1:" + str(TestFixtures.I2P_CLIENT["port"]),
            "--injector-ep",
            "i2p:" + injector_i2p_public_id,
            *I2P_SERVICE_ARGS,
            "--managed-i2pd-sam-port", str(TestFixtures.I2P_CLIENT_SAM_PORT),
            "--i2p-hops-per-tunnel",
            str(TestFixtures.I2P_FAST_TUNNEL_HOP_COUNT),
        ],
    )
    # wait for the client's own i2pd to confirm its tunnels are usable
    # (self-connection check). Without this, I2pService may still restart
    # i2pd under us and swap destinations mid-request, so writes land in
    # dead tunnels and the injector never sees the request.
    await wait_for_benchmark(client, TestFixtures.I2P_SERVICE_READY_REGEX)
    await wait_for_benchmark(client, TestFixtures.I2P_TUNNEL_READY_REGEX)

    if size_of_transported_blob == None:
        content = safe_random_str(TestFixtures.RESPONSE_LENGTH)
        await try_fetch_over_i2p(content)
    else:
        await try_fetch_bytes_over_i2p(size_of_transported_blob)


@pytest.mark.skipif(
    not IS_I2P_BUILD, reason="skipping i2p because this build has no i2p"
)
@pytest.mark.skipif(
    not TestFixtures.I2P_EXTERNAL_INJECTOR_B32,
    reason="TestFixtures.I2P_EXTERNAL_INJECTOR_B32 is empty — set it to run this test",
)
@pytest.mark.timeout(TestFixtures.I2P_TRANSPORT_TIMEOUT)
@pytest.mark.asyncio
async def test_i2p_transport_external_injector() -> None:
    """
    Same shape as test_i2p_transport, but the injector is NOT spawned by the
    test — it must already be running at
    TestFixtures.I2P_EXTERNAL_INJECTOR_B32. The client is pointed at that b32,
    then we fetch a known public URL through the client's HTTP proxy port.
    In case the injector is guarded behind credentials, they should be
    fed by setting `OUINET_INJECTOR_CREDENTIALS="user:password"` env variable
    """
    injector_ep = "i2p:" + TestFixtures.I2P_EXTERNAL_INJECTOR_B32

    client_args = [
        "--disable-origin-access",
        "--listen-on-tcp",
        "127.0.0.1:" + str(TestFixtures.I2P_CLIENT["port"]),
        "--injector-ep", injector_ep,
        *I2P_SERVICE_ARGS,
        "--managed-i2pd-sam-port", str(TestFixtures.I2P_CLIENT_SAM_PORT),
        "--i2p-hops-per-tunnel", str(TestFixtures.I2P_FAST_TUNNEL_HOP_COUNT),
    ]
    if TestFixtures.I2P_EXTERNAL_INJECTOR_PUBLIC_KEY:
        client_args += [
            "--cache-http-public-key",
            TestFixtures.I2P_EXTERNAL_INJECTOR_PUBLIC_KEY,
        ]
    if TestFixtures.I2P_EXTERNAL_INJECTOR_CREDENTIALS:
        client_args += [
            "--injector-credentials",
            TestFixtures.I2P_EXTERNAL_INJECTOR_CREDENTIALS,
        ]

    client = run_i2p_client(
        name=TestFixtures.I2P_CLIENT["name"],
        idx_key=None,
        args=client_args,
    )

    await wait_for_benchmark(client, TestFixtures.I2P_SERVICE_READY_REGEX)
    await wait_for_benchmark(client, TestFixtures.I2P_TUNNEL_READY_REGEX)

    url = TestFixtures.I2P_EXTERNAL_INJECTOR_PROBE_URL
    errors: List[Exception] = []
    for i in range(TestFixtures.MAX_NO_OF_TRIAL_I2P_REQUESTS):
        print(f"external-injector fetch attempt {i + 1}: {url}")
        try:
            response = await request_url(
                TestFixtures.I2P_CLIENT["port"],
                url,
                dict(TestFixtures.PUBLIC_INJECTOR_I2P_ROUTE),
            )
            assert response.status_code == 200
            return
        except Exception as e:
            errors.append(e)
            print(f"attempt {i + 1} failed: {e}")
            await asyncio.sleep(TestFixtures.I2P_TUNNEL_HEALING_PERIOD)
    raise IOError(f"failed to fetch {url} via external I2P injector", errors)


@pytest.mark.skipif(
    not IS_I2P_BUILD, reason="skipping i2p because this build has no i2p"
)
@pytest.mark.timeout(TestFixtures.I2P_TRANSPORT_TIMEOUT)
@pytest.mark.asyncio
async def test_bep5_caching_of_i2p_served_content(http_server) -> None:
    """
    Starts an echoing http server, an injector and client1 and send a unique http
    request to the echoing http server through the client1 --i2p--> injector -> http server
    and make sure it gets the correct echo. Then start client2 which does not know the injecter
    and request the same url over bep5 dht and the test makes sure that client2 also gets
    the content
    """
    # Injector
    i2pinjector = run_i2p_injector_with_cache_pub_key(
        args=[
            "--listen-on-i2p", "true",
            *I2P_SERVICE_ARGS,
            "--managed-i2pd-sam-port", str(TestFixtures.I2P_INJECTOR_SAM_PORT),
            "--i2p-hops-per-tunnel", str(TestFixtures.I2P_FAST_TUNNEL_HOP_COUNT),
            "--log-level",
            "DEBUG",
        ]
    )
    await wait_for_benchmark(i2pinjector, TestFixtures.BEP5_PUBK_ANNOUNCE_REGEX)
    index_key = i2pinjector.get_index_key()
    assert index_key
    print("Index key is: " + index_key)

    # wait for the I2P service to become available
    await wait_for_benchmark(i2pinjector, TestFixtures.I2P_SERVICE_READY_REGEX)

    # wait for the I2P session tunnel to be created
    injector_i2p_public_id = (await wait_for_benchmark(i2pinjector, TestFixtures.I2P_TUNNEL_READY_REGEX)).group(1)
    assert injector_i2p_public_id

    # wait so the injector id gets advertised on the DHT
    logging.debug(
        "waiting "
        + str(TestFixtures.I2P_DHT_ADVERTIZE_WAIT_PERIOD)
        + " secs for the tunnel to get advertised on the DHT..."
    )

    # TODO: do not wait a fixed time, check for output
    await asyncio.sleep(TestFixtures.I2P_DHT_ADVERTIZE_WAIT_PERIOD)

    # client. We try and retry making the client until it is okay
    content_delivered_over_i2p = False

    # use only Proxy or Injector mechanisms
    current_client = run_i2p_client(
        name=TestFixtures.I2P_CLIENT["name"],
        idx_key=None,
        args=[
            "--disable-origin-access",
            "--cache-type",
            "bep5-http",
            "--cache-private",
            "--cache-http-public-key", index_key,
            "--listen-on-tcp", "127.0.0.1:" + str(TestFixtures.I2P_CLIENT["port"]),
            *I2P_SERVICE_ARGS,
            "--managed-i2pd-sam-port", str(TestFixtures.I2P_CLIENT_SAM_PORT),
            "--injector-ep", "i2p:" + injector_i2p_public_id,
            "--i2p-hops-per-tunnel",
            str(TestFixtures.I2P_FAST_TUNNEL_HOP_COUNT),
        ],
    )

    # wait for self-connection check to pass before fetching
    await wait_for_benchmark(current_client, TestFixtures.I2P_SERVICE_READY_REGEX)
    await wait_for_benchmark(current_client, TestFixtures.I2P_TUNNEL_READY_REGEX)
    content = safe_random_str(TestFixtures.RESPONSE_LENGTH)
    try:
        response = await try_fetch_over_i2p(content)
        assert_ok(response, content)
        content_delivered_over_i2p = True
    except:
        i2pclient: OuinetProcess = proc_list.pop()
        await i2pclient.stop()

    assertTrue(content_delivered_over_i2p)

    # Start cache client which supposed to read the response from cache, use only Cache mechanism
    cache_client = run_tcp_client(
        name=TestFixtures.CACHE_CLIENT[1]["name"],
        args=[
            "--disable-origin-access",
            "--disable-proxy-access",
            "--cache-type",
            "bep5-http",
            "--cache-http-public-key",
            str(index_key),
            "--listen-on-tcp",
            "127.0.0.1:" + str(TestFixtures.CACHE_CLIENT[1]["port"]),
            "--front-end-ep",
            "127.0.0.1:" + str(TestFixtures.CACHE_CLIENT[1]["fe_port"]),
        ],
    )

    await wait_for_dht_ready(cache_client)
    port = TestFixtures.CACHE_CLIENT[1]["port"]
    assert isinstance(port, int)
    response = await get_cached_echo(port, content)

    # Make sure it was served from cache
    # This might be wrong: if it is not served from cache it last for ever or we should
    # have a common clue and then check where it was served from.
    assert response.headers['X-Ouinet-Source'] == 'dist-cache'
    await wait_for_benchmark(cache_client, TestFixtures.RESPONSE_RECEIVED_FROM_CACHE)


@pytest.mark.timeout(TestFixtures.BEP3_CACHE_TIMEOUT)
@pytest.mark.asyncio
@pytest.mark.parametrize("content_length", [TestFixtures.RESPONSE_LENGTH, TestFixtures.MULTI_BLOCK_RESPONSE_LENGTH])
async def test_bep3_cache_over_i2p(http_server, log, content_length):
    """
    Tests BEP3 cache over I2P: client1 fetches content via TCP injector,
    caches it and announces to BEP3 tracker over I2P. After injector is stopped,
    client2 looks up peers via the same BEP3 tracker and retrieves from cache.

    Parametrized over content_length to cover both a small single-chunk payload
    and a >64KB payload that spans multiple cache chunks.
    """
    banner = (
        "\n" + "*" * 78
        + f"\n*** test_bep3_cache_over_i2p: content_length = {content_length} bytes"
        + "\n" + "*" * 78 + "\n"
    )
    print(banner)
    logging.info(banner)
    logging.debug("Hello!")
    # TCP Injector (provides signing key, no I2P needed)
    injector = run_tcp_injector(
        ["--listen-on-tcp", "127.0.0.1:" + str(TestFixtures.TCP_INJECTOR_PORT)],
    )
    await wait_for_benchmark(injector, TestFixtures.TCP_INJECTOR_PORT_READY_REGEX)
    await wait_for_benchmark(injector, TestFixtures.BEP5_PUBK_ANNOUNCE_REGEX)
    index_key = injector.get_index_key()
    assert len(index_key) > 0

    # Client1: fetches via TCP injector, caches and announces to BEP3 tracker
    client = run_tcp_client(
        name=TestFixtures.CACHE_CLIENT[0]["name"],
        args=[
            "--cache-type",
            "bep3-http-over-i2p", "--cache-http-public-key", str(index_key),
            "--i2p-bep3-tracker", TestFixtures.BEP3_TRACKER_ID,
            *I2P_SERVICE_ARGS,
            "--managed-i2pd-sam-port", str(TestFixtures.I2P_CACHE_CLIENT_SAM_PORTS[0]),
            "--disable-origin-access",
            "--disable-proxy-access",
            "--listen-on-tcp", "127.0.0.1:" + str(TestFixtures.CACHE_CLIENT[0]["port"]),
            "--front-end-ep", "127.0.0.1:" + str(TestFixtures.CACHE_CLIENT[0]["fe_port"]),
            "--injector-ep", "tcp:127.0.0.1:" + str(TestFixtures.TCP_INJECTOR_PORT),
            "--i2p-hops-per-tunnel", str(TestFixtures.I2P_FAST_TUNNEL_HOP_COUNT),
        ],
    )

    await wait_for_benchmark(client, TestFixtures.TCP_CLIENT_PORT_READY_REGEX)

    # Wait for I2P tunnel to be ready (needed for BEP3 tracker communication)
    await wait_for_benchmark(client, TestFixtures.I2P_TUNNEL_READY_REGEX)
    # Wait for BEP3 announcer to be fully ready (server tunnel + tracker)
    await wait_for_benchmark(client, TestFixtures.BEP3_ANNOUNCER_READY_REGEX)
    # Wait for the announcer's BEP3 tracker handshake probe to succeed: this
    # is the only signal that the I2P path to the tracker is actually usable.
    await wait_for_benchmark(client, TestFixtures.BEP3_HANDSHAKE_DONE_REGEX)

    # For small content, use the echo endpoint (content in URL — inherently
    # unique per run). For large content, use the sized-content endpoint plus
    # a random nonce to force a unique URL per run so we don't hit stale
    # tracker announces pointing at peers from prior runs.
    use_sized = content_length > 4096
    if use_sized:
        sized_nonce = safe_random_str(16)
        response = await request_sized_content(
            TestFixtures.CACHE_CLIENT[0]["port"],
            content_length,
            sized_nonce,
        )
        assertEquals(response.status_code, 200)
        expected_body = response.content
        assertEquals(len(expected_body), content_length)
    else:
        content = safe_random_str(content_length)
        response = await request_echo(TestFixtures.CACHE_CLIENT[0]["port"], content)
        assertEquals(response.status_code, 200)
        assertEquals(response.text, content)

    # Shut injector down to ensure, because why not. Note that the cache client
    # wouldn't download the resource from the injector anyway because it's
    # instructed to get it from the dcache.
    await injector.stop()

    # Wait for client to cache the response
    await wait_for_benchmark(client, TestFixtures.CACHE_CLIENT_REQUEST_STORED_REGEX)

    # Wait for client1 to actually announce the cached entry to the BEP3 tracker
    # over I2P. Without this, client2 may query the tracker before client1 is
    # registered as a peer for this infohash and get_cached_echo will spin
    # through its retries before the i2p transport has any peers to offer.
    await wait_for_benchmark(client, TestFixtures.BEP3_ANNOUNCE_SUCCESS_REGEX)

    # Capture client1's serving b32 (the canonical address the tracker should
    # hand to client2). The constructor of Bep3Tracker logs this line very
    # early, so by the time the announce has succeeded it must be set.
    client1_b32 = client._proc_protocol.bep3_serving_b32
    assert client1_b32, "client1 did not log its serving b32 identity"
    print(f"client1 serving b32: {client1_b32}.b32.i2p")

    # Client2: retrieves from BEP3 distributed cache (no injector)
    cache_client = run_tcp_client(
        TestFixtures.CACHE_CLIENT[1]["name"],
        args=[
            "--cache-type",
            "bep3-http-over-i2p",
            "--cache-http-public-key",
            str(index_key),
            "--i2p-bep3-tracker",
            TestFixtures.BEP3_TRACKER_ID,
            "--disable-origin-access",
            "--disable-proxy-access",
            *I2P_SERVICE_ARGS,
            "--managed-i2pd-sam-port", str(TestFixtures.I2P_CACHE_CLIENT_SAM_PORTS[1]),
            "--listen-on-tcp",
            "127.0.0.1:" + str(TestFixtures.CACHE_CLIENT[1]["port"]),
            "--front-end-ep",
            "127.0.0.1:" + str(TestFixtures.CACHE_CLIENT[1]["fe_port"]),
            "--i2p-hops-per-tunnel",
            str(TestFixtures.I2P_FAST_TUNNEL_HOP_COUNT),
        ],
    )

    # Wait for client2's I2P tunnel (needed to talk to BEP3 tracker)
    await wait_for_benchmark(cache_client, TestFixtures.TCP_CLIENT_PORT_READY_REGEX)
    await wait_for_benchmark(cache_client, TestFixtures.I2P_TUNNEL_READY_REGEX)
    await wait_for_benchmark(cache_client, TestFixtures.BEP3_ANNOUNCER_READY_REGEX)

    # Wait for the BEP3 tracker handshake probe to actually succeed: a local
    # The handshake probe round-trips through the tracker
    # and only logs success once that path actually works.
    await wait_for_benchmark(cache_client, TestFixtures.BEP3_HANDSHAKE_DONE_REGEX)

    # Register a dynamic benchmark on client2 that fires when the BEP3 parser
    # emits a `found peer dest:` line carrying client1's exact b32. The process
    # protocol re-reads its benchmarks dict on every line, so adding at runtime
    # is safe. We await it after get_cached_echo, when the lookup has surely
    # fired.
    b32_match_regex = (
        r"[\s\S]*BEP3 tracker: found peer dest: "
        + re.escape(client1_b32)
        + r"\.b32\.i2p[\s\S]*"
    )
    cache_client.callbacks[b32_match_regex] = False


    # Retrieve cached content
    # Force the BEP3/I2P dcache route — without this Route::choose
    # (src/route.cpp:378) defaults to Bep5Http and the BEP3 lookup
    # path in cache/client.cpp:513 is never taken.
    if use_sized:
        response = await get_cached_sized_content(
            TestFixtures.CACHE_CLIENT[1]["port"],
            expected_body,
            sized_nonce,
            retry_delay=TestFixtures.I2P_TUNNEL_HEALING_PERIOD,
            headers=TestFixtures.DCACHE_I2P_ROUTE,
        )
    else:
        response = await get_cached_echo(
            TestFixtures.CACHE_CLIENT[1]["port"],
            content,
            retry_delay=TestFixtures.I2P_TUNNEL_HEALING_PERIOD,
            headers=TestFixtures.DCACHE_I2P_ROUTE,
        )

    # By this point client2 has gone through one or more get_peers rounds; if
    # the tracker is doing its job and our parser decoded it correctly, one of
    # those `found peer dest:` lines must equal client1's b32. Stall here
    # otherwise — a non-match means the tracker/parser path is broken even if
    # the rest of the cache flow happens to work for unrelated reasons.
    await wait_for_benchmark(cache_client, b32_match_regex)
    banner = (
        "\n" + "*" * 78
        + f"\n*** BEP3 B32 MATCH: client2 parsed client1's b32 from tracker"
        + f"\n*** client1.b32 = {client1_b32}.b32.i2p"
        + "\n" + "*" * 78 + "\n"
    )
    print(banner)
    logging.info(banner)

    # Wait for cache client to announce it has the response
    await wait_for_benchmark(cache_client, TestFixtures.I2P_ANNOUNCER_ANNOUNCED_REGEX)
    # Make sure client1 served it and client2 got it from cache
    await wait_for_benchmark(client, TestFixtures.CACHE_CLIENT_I2P_REQUEST_SERVED)
    await wait_for_benchmark(cache_client, TestFixtures.RESPONSE_RECEIVED_FROM_CACHE)
    # Make sure client2 got it from cache
    assert response.headers['X-Ouinet-Source'] == 'dist-cache'


# ---------------------------------------------------------------------------
# I2P health-check benchmark
# ---------------------------------------------------------------------------
# Launches a minimal I2P client, waits for the first "Self connection passed"
# health-check line, records elapsed time, stops the client, optionally wipes the repo,
# repeats. Prints pass/fail counts and avg/median/min/max elapsed on passes.
#
import statistics


async def _run_one_i2p_hc(iteration: int) -> tuple[bool, float, int]:
    start = time()
    client = run_i2p_client(
        name="i2p_hc_bench",
        idx_key=None,
        args=[
            "--listen-on-tcp", "127.0.0.1:8074",
            # dummy injector-ep so we activate i2p service
            # we never connect to it as only the HC path matters here.
            "--injector-ep", "i2p:" + TestFixtures.BEP3_TRACKER_ID,
            *I2P_SERVICE_ARGS,
            "--managed-i2pd-sam-port", str(TestFixtures.I2P_CLIENT_SAM_PORT),
            "--i2p-hops-per-tunnel", str(TestFixtures.I2P_FAST_TUNNEL_HOP_COUNT),
        ],
    )
    # Count every "Health check failed in self connection" line this client
    # emits during this iteration, so we can report how many HC rounds had
    # to cycle through before one passed.
    client.regex_counters[TestFixtures.I2P_HC_SELF_CONN_FAIL_REGEX] = 0
    try:
        await asyncio.wait_for(
            wait_for_benchmark(client, TestFixtures.I2P_SERVICE_READY_REGEX),
            timeout=TestFixtures.I2P_HC_BENCH_PER_RUN_TIMEOUT_S,
        )
        ok = True
    except asyncio.TimeoutError:
        ok = False
    self_conn_fails = client.regex_counters[TestFixtures.I2P_HC_SELF_CONN_FAIL_REGEX]
    return ok, time() - start, self_conn_fails


def _print_i2p_hc_bench_config():
    print("\n===== I2P health-check bench config =====")
    print(f"runs:                   {TestFixtures.I2P_HC_BENCH_RUNS}")
    print(f"hops per tunnel:        {TestFixtures.I2P_FAST_TUNNEL_HOP_COUNT}")
    print(f"per-run timeout:        {TestFixtures.I2P_HC_BENCH_PER_RUN_TIMEOUT_S}s")
    print(f"keep repo between runs: {TestFixtures.I2P_HC_BENCH_KEEP_REPO_BETWEEN_ITERATIONS}")
    print("==========================================\n")


@pytest.mark.asyncio
async def test_i2p_health_check_bench():
    _print_i2p_hc_bench_config()

    results: list[tuple[bool, float, int]] = []
    pass_elapsed: list[float] = []
    total_self_conn_fails = 0

    for i in range(TestFixtures.I2P_HC_BENCH_RUNS):
        print(f"\n=== I2P HC bench iteration {i + 1}/{TestFixtures.I2P_HC_BENCH_RUNS} ===")
        try:
            ok, elapsed, self_conn_fails = await _run_one_i2p_hc(i)
        except Exception as e:
            print(f"iteration {i + 1} raised: {e}")
            ok, elapsed, self_conn_fails = (
                False,
                TestFixtures.I2P_HC_BENCH_PER_RUN_TIMEOUT_S,
                0,
            )
        results.append((ok, elapsed, self_conn_fails))
        if ok:
            pass_elapsed.append(elapsed)
        total_self_conn_fails += self_conn_fails

        print(
            f"iteration {i + 1}: ok={ok}, elapsed={elapsed:.1f}s, "
            f"self_conn_fails={self_conn_fails}"
        )

        n_so_far = len(results)
        fails_so_far = n_so_far - len(pass_elapsed)
        line = (
            f"running stats @ {n_so_far}/{TestFixtures.I2P_HC_BENCH_RUNS}: "
            f"passed={len(pass_elapsed)} ({100 * len(pass_elapsed) / n_so_far:.1f}%) "
            f"failed={fails_so_far}  "
            f"self_conn_fails total={total_self_conn_fails} "
            f"avg/run={total_self_conn_fails / n_so_far:.2f}"
        )
        if pass_elapsed:
            line += (
                f"  avg={statistics.mean(pass_elapsed):.1f}s"
                f"  median={statistics.median(pass_elapsed):.1f}s"
                f"  min={min(pass_elapsed):.1f}s"
                f"  max={max(pass_elapsed):.1f}s"
            )
        print(line)

        # Stop & drop any processes from this iteration. We can't rely 
        # on process_janitor because the test hasn't finished
        for p in list(proc_list):
            try:
                await p.stop()
            except Exception as e:
                print(f"warning: stop() for {p.name()} raised: {e}")
        proc_list.clear()

        # Optionally keeping the repo which reuses the identity + HC keypairs
        # across iterations 
        bench_repo = join(TestFixtures.REPO_FOLDER_NAME, "i2p_hc_bench")
        if not TestFixtures.I2P_HC_BENCH_KEEP_REPO_BETWEEN_ITERATIONS and exists(bench_repo):
            rmtree(bench_repo)

    n = TestFixtures.I2P_HC_BENCH_RUNS
    passed = len(pass_elapsed)
    failed = n - passed

    _print_i2p_hc_bench_config()
    print("===== I2P health-check bench summary =====")
    print(f"runs:                   {n}")
    print(f"passed:                 {passed}  ({100 * passed / n:.1f}%)")
    print(f"failed:                 {failed}  ({100 * failed / n:.1f}%)")
    print(f"self_conn_fails total:  {total_self_conn_fails}")
    print(f"self_conn_fails avg/run:{total_self_conn_fails / n:.2f}")
    if pass_elapsed:
        print(f"avg pass:               {statistics.mean(pass_elapsed):.1f}s")
        print(f"median pass:            {statistics.median(pass_elapsed):.1f}s")
        print(f"min pass:               {min(pass_elapsed):.1f}s")
        print(f"max pass:               {max(pass_elapsed):.1f}s")
    print("===========================================\n")

    assert pass_elapsed, "no run reached health-check pass"
