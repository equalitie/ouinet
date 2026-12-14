# Copyright 2018 eQualit.ie
# See LICENSE for other credits and copying information

# Constants used in the test
import logging
import os


class TestFixtures:
    LOGGING_LEVEL = logging.DEBUG  # Change true to turn on debugging
    KEEP_IO_ALIVE_PULSE_INTERVAL = 60  # seconds

    SIMULATE_I2P_EXTERNAL_DISCOVERY = True

    FATAL_ERROR_INDICATOR_REGEX = r"[\s\S]*\[ABORT\][\s\S]*"
    DEFAULT_PROCESS_TIMEOUT = 15  # seconds
    TCP_TRANSPORT_TIMEOUT = 30
    I2P_TRANSPORT_TIMEOUT = 600
    I2P_BROWSER_TEST_TIMEOUT = 3600 * 24
    IPFS_CACHE_TIMEOUT = 900
    BEP5_CACHE_TIMEOUT = 900
    BEP3_CACHE_TIMEOUT = I2P_TRANSPORT_TIMEOUT + BEP5_CACHE_TIMEOUT

    #BEP3_TRACKER_ID = "z2tfkf4t23gig3nfybnat2qarjl2f7dctcj63khfluqt2fdoikpa.b32.i2p" #Zzzot
    #BEP3_TRACKER_ID = "w7tpbzncbcocrqtwwm3nezhnnsw4ozadvi2hmvzdhrqzfxfum7wa.b32.i2p" #dg2 famous tracker
    BEP3_TRACKER_ID = "2rkpwc6l5phjeqdxyjodbkia4b6w44vh6wemzo3hdu6ycfmraaiq.b32.i2p" #opentracker-i2p

    TEST_TIMEOUT = {
        "i2p_browser_test": I2P_TRANSPORT_TIMEOUT,
        "test_bep5_caching_of_i2p_served_content": I2P_TRANSPORT_TIMEOUT
        + BEP5_CACHE_TIMEOUT,
        "test_externally_discovered_i2p_injector": I2P_TRANSPORT_TIMEOUT,
        "test_i2p_i2cp_server": I2P_TRANSPORT_TIMEOUT,
        "test_i2p_transport": I2P_TRANSPORT_TIMEOUT,
        "test_i2p_transport_speed_1KB": I2P_TRANSPORT_TIMEOUT,
        "test_i2p_transport_speed_1MB": I2P_TRANSPORT_TIMEOUT,
        "test_tcp_transport": TCP_TRANSPORT_TIMEOUT,
        "test_ipfs_cache": IPFS_CACHE_TIMEOUT,
        "test_bep5_cache": BEP5_CACHE_TIMEOUT,
        "test_bep5_seed": BEP5_CACHE_TIMEOUT,
        "test_tcp_cache": TCP_TRANSPORT_TIMEOUT,
        "test_cache": TCP_TRANSPORT_TIMEOUT,
        "test_wikipedia_mainline": BEP5_CACHE_TIMEOUT,
    }

    # BENCHMARK REGEX INDICES
    READY_REGEX_INDEX = 0
    INDEX_READY_REGEX_INDEX = 1
    REQUEST_CACHED_REGEX_INDEX = 2

    REPO_FOLDER_NAME = "/tmp/ouinet_python_test"
    # TODO: they should be in the same dir I think
    I2P_FOLDER_NAME = "i2p"

    INJECTOR_CONF_FILE_NAME = "ouinet-injector.conf"
    INJECTOR_CONF_FILE_CONTENT = "open-file-limit = 32768\n"

    I2P_INJECTOR_NAME = "i2p_injector"
    I2P_SERVICE_READY_REGEX = r"[\s\S]*Self connection passed. SAM endpoint:\s*(\S+)$"
    I2P_HC_SELF_CONN_FAIL_REGEX = r"[\s\S]*Health check failed in self connection[\s\S]*"
    I2P_TUNNEL_READY_REGEX = r"[\s\S]*I2P Session created, local_addr:\s*(\S+)$"
    I2P_ANNOUNCER_ANNOUNCED_REGEX = r"[\s\S]*BEP3 announced\s*(\S+)$"

    I2P_INJECTOR_PRIVATE_KEY = "KWi-Y9dah6Acn52RFt6AnbAgr~c6zn0p9wSkuJMfiOe1tRAJ3wxxM36Hx1ASDS0no9EXoWBMk4EkiTSC7p4FNAuODhpTzITKQowOyBUWwSJnC4xzTYdturDqaZ3kJAPXgfxZoCQyPHMy3p8x7I7A3g03Pmlt26pQPF7slbUfp~Gptl0lQVKCwpHoIc1WlgcCzZDEAjCRcAuw36r5tluL3qrHVcJhsv73ZBq-ZfOoWAgi5D~UsUoq82EdpvpC6B37I9Gsj44IDByAG7xvG44R9RiJ3-ZBbGkAebJXhOtWFcoDoX~pnOcscY~q8C6HdYVG7gsfMWwW0cmD8YsCx0eYAByqMB~lmOWcEiBXFMj3Mcswtsk-5vSZmoiRvYs57g2hq8EHGm77~bOmoseUan2NjJRDwiCJa4X8jWv2qbYN84hEa2vALoxfNNoc0Feq3N9MjACf6H0kg4BpqBS0qG0wXHEjH9L~TwmpkdnjpB8iW2jp~v7XGjm7q5S2ycySQrHxBQAEAAEAAPGosOGDfqdjVcsK1h4tnCQUvuDyOOq1nI9bA2XCCje8T77VNux4z7IncMAZy02G04WD2bYCDusTgbeKCgtGdVoiF9zT3wpqOmpSDfs1fPPnIDZrTt1CJHg4vnu~RhqBoaXLRFjsojZ4lC~UYXWKaawTm0~mvexvSzzXOYwlzAi0Cgp1zHNPHS8BI9afnQjvNGLzdNaZ4gHlC1Am0iNmUA0WvQ3OsZFC7HRoOa9FtzLg8FCgKrIcNORCJKRIknrC7ODVnd5WJsEfrVTQlQXeBwB56POz1lrEEtSRHlMIap6YhKGSDKBpAUubrGqYtkiiOAXJp1QCAqyPaLeZumf2VeJ9AeU6lVvqP6dK3sDf7Tj2lbF7O92LlanedKNoEDa1Ow=="
    I2P_INJECTOR_ADDRESS_RECEIVED_REGEX = r"[\s\S]*Received: I2P seeder[\s\S]*"
    I2P_CLIENT_FINISHED_READING_REGEX = r"[\s\S]*Finish reading[\s\S]*"
    I2P_CLIENT_ERROR_READING_REGEX = (
        r"[\s\S]*Error in getting i2p seeder response[\s\S]*"
    )

    # Each managed i2pd instance needs a distinct SAM port (i2pd's SAMBridge
    # derives portUDP = portTCP-1, which wraps to 65535 when portTCP is 0).
    I2P_INJECTOR_SAM_PORT = 17656
    I2P_CLIENT_SAM_PORT   = 17657
    # BEP3 cache test runs both cache clients with I2P; give each its own port.
    I2P_CACHE_CLIENT_SAM_PORTS = [17658, 17659]

    I2P_CLIENT = {
        "name": "cacheless_i2p_client",
        "port": 3888,
        # Distinct fe_port so this fixture can be run alongside CACHE_CLIENT[0]
        # (which defaults to 8078) without a front-end port collision.
        "fe_port": 8081,
        "i2cp_port": 7454,
    }
    I2P_DISCOVERED_ID_ANNOUNCE_PORT = 8998

    I2P_ANON_TUNNEL_HOP_COUNT = 3
    I2P_FAST_TUNNEL_HOP_COUNT = 1

    # I2P health-check benchmark (test_i2p_health_check_bench).
    I2P_HC_BENCH_RUNS = 10
    I2P_HC_BENCH_PER_RUN_TIMEOUT_S = 15 * 60
    # Keep /tmp/ouinet_python_test between iterations so identity + HC
    # keypairs are reused. False = cold boot each iteration.
    I2P_HC_BENCH_KEEP_REPO_BETWEEN_ITERATIONS = True

    # External I2P injector used by test_i2p_transport_external_injector.
    I2P_EXTERNAL_INJECTOR_B32 = "pp5iz5tqejgqgutclghxguqhcaklf6oanmfpt5x7mbphdijqtzva.b32.i2p"
    I2P_EXTERNAL_INJECTOR_PUBLIC_KEY = "111897ee030d7a8f475adce064f07f72b71ec628d8273f42dcb28f1f4a0cca3f"
    # Proxy credentials for the external injector, in "user:password" form.
    # Read from the environment passed, e.g.
    #   OUINET_INJECTOR_CREDENTIALS=user:password python -m pytest ...
    I2P_EXTERNAL_INJECTOR_CREDENTIALS = os.environ.get(
        "OUINET_INJECTOR_CREDENTIALS", ""
    )
    # Public URL fetched through the external injector in
    # test_i2p_transport_external_injector; must be reachable from the
    # injector
    I2P_EXTERNAL_INJECTOR_PROBE_URL = "http://example.org/"

    # X-Ouinet-Route header values that force a specific transport for a
    # request. Route::choose (src/route.cpp) defaults to Bep5Http when no
    # such header is present, so BEP3-over-I2P tests must pass one of these.
    PUBLIC_INJECTOR_I2P_ROUTE = {"X-Ouinet-Route": "PublicInjector Bep3HTTPOverI2P"}
    DCACHE_I2P_ROUTE = {"X-Ouinet-Route": "DCache Bep3HTTPOverI2P"}

    MAX_NO_OF_I2P_CLIENTS = 5
    MAX_NO_OF_TRIAL_I2P_REQUESTS = 5

    TCP_INJECTOR_NAME = "tcp_injector"
    TCP_INJECTOR_PORT_READY_REGEX = r"[\s\S]*TCP address[\s\S]*"
    # TCP_INJECTOR_PORT_READY_REGEX = "TCP address"
    # Don't use 7070 it is used by I2PD 
    TCP_INJECTOR_PORT = 7090

    CACHE_INJECTOR_NAME = "cache_injector"

    # TEST_PAGE_BODY = b"<html><body>TESTPAGE</body></html>\n"
    TEST_HTTP_SERVER_PORT = 7080
    RESPONSE_LENGTH = 20
    MULTI_BLOCK_RESPONSE_LENGTH = 96 * 1024

    CLIENT_CONFIG_FILE_NAME = "ouinet-client.conf"
    TCP_CLIENT = {"name": "tcp_client", "port": 8075, "fe_port": 8099}
    TCP_CLIENT_PORT_READY_REGEX = r"[\s\S]*listening to browser requests[\s\S]*"
    TCP_CLIENT_DISCOVERY_START = (
        r"[\s\S]*LocalPeerDiscovery: starting with advertised endpoints[\s\S]*"
    )
    CACHE_CLIENT = [
        {"name": "cache_client_1", "port": 8074, "fe_port": 8078},
        {"name": "cache_client_2", "port": 8073, "fe_port": 8079},
    ]
    CACHE_CLIENT_REQUEST_STORED_REGEX = r"[\s\S]*HTTP store:[\s\S]*"
    CACHE_CLIENT_PEER_FOUND = (
        r"[\s\S]*LocalPeerDiscovery: Found local ouinet peer[\s\S]*"
    )

    # Logged by the I2P cache server in client.cpp once a peer's PROPFIND or
    # GET has been successfully written back over the I2P stream. Used by the
    # BEP3-over-I2P cache test to confirm the seeding client actually served
    # the request (serve_utp_req/serve_local ENDthe uTP  never fires on the I2P cache).
    CACHE_CLIENT_I2P_REQUEST_SERVED = (
        r'[\s\S]*serve_i2p_req/serve_local END; ec="Success"[\s\S]*'
    )
    BEP3_ANNOUNCER_READY_REGEX = r"[\s\S]*I2P announcer successfully initiated[\s\S]*"
    # Logged by I2pAnnouncer::Loop in src/ouiservice/i2p/announcer.cpp once
    # the entry has been successfully announced to the BEP3 tracker over I2P.
    BEP3_ANNOUNCE_SUCCESS_REGEX = r"[\s\S]*BEP3 announced[\s\S]*"
    # Logged by I2pTrackerClient::handshake in src/ouiservice/i2p/tracker.cpp
    # once a probe round-trip to the BEP3 tracker has succeeded over I2P, i.e.
    # the I2P path (lease-set + tunnel) is actually usable for tracker requests.
    BEP3_HANDSHAKE_DONE_REGEX = (
        r"[\s\S]*BEP3 tracker: tracker handshake successful[\s\S]*"
    )
    # Logged once in Bep3Tracker's constructor; the captured group is the
    # 52-char base32 of our serving destination's IdentHash — i.e. the b32
    # other clients should see as a peer for our infohash.
    BEP3_SERVING_IDENTITY_REGEX = (
        r"[\s\S]*BEP3 tracker: serving identity b32=([a-z2-7]{52})\.b32\.i2p[\s\S]*"
    )

    FIRST_CLIENT_CONF_FILE_CONTENT = "open-file-limit = 4096\n"

    RESPONSE_RECEIVED_FROM_CACHE = r"[\s\S]*X-Ouinet-Source: dist-cache[\s\S]*"

    IPNS_ID_ANNOUNCE_REGEX = r"[\s\S]*IPNS Index: ([A-Za-z0-9]+)[\s\S]*"
    BEP5_PUBK_ANNOUNCE_REGEX = r"[\s\S]*BEP5 Index: ([0-9A-Fa-f]+)[\s\S]*"
    BEP5_PUBK_ANNOUNCE_REGEX = r"HTTP signing public key \(Ed25519\): ([a-zA-Z0-9]+)"
    BEP5_PUBK_ANNOUNCE_REGEX = (
        r"[\s\S]*HTTP signing public key \(Ed25519\): ([a-zA-Z0-9]+)[\s\S]*"
    )
    BEP5_REQUEST_CACHED_REGEX = r"[\s\S]*X-Ouinet-Injection:[\s\S]*"
    START_OF_IPNS_RESOLUTION_REGEX = r"[\s\S]*Resolving IPNS address: [\s\S]*"
    IPFS_CACHE_READY_REGEX = r"[\s\S]*IPNS ID has been resolved successfully[\s\S]*"
    BEP5_CACHE_READY_REGEX = r"[\s\S]*BT DHT: Successfully stored contacts[\s\S]*"  # r"[\s\S]*BEP5 index: bootstrapped BitTorrent DHT[\s\S]*" TODO: Replace with correct regex.
    IPFS_REQUEST_CACHED_REGEX = (
        r"[\s\S]*Request was successfully published to cache[\s\S]*"
    )
    BEP5_REQUEST_CACHED_REGEX = r"[\s\S]*BEP5 index: inserted key[\s\S]*"
    BEP5_RESPONSE_CACHED_REGEX = r"[\s\S]*BEP5 index: insertion finished[\s\S]*"
    NO_OF_CACHED_MESSAGES_REQUIRED = 1
    RETRIEVED_FROM_CACHE_REGEX = r"[\s\S]*Response was retrieved from cache[\s\S]*"
    MAX_NO_OF_TRIAL_CACHE_REQUESTS = 5
    TRIAL_CACHE_REQUESTS_WAIT = 20

    MAINNET_INJECTOR_HASH = "zh6ylt6dghu6swhhje2j66icmjnonv53tstxxvj6acu64sc62fnq"
    FRESH_SUCCESS_REGEX = (
        r'[\s\S]*(?:fresh|cache_miss)/injector Finish; ec="Success"[\s\S]*'
    )
    DHT_CONTACTS_STORED_REGEX = r"[\s\S]*DHT: Successfully stored contacts[\s\S]*"
    DHT_INITIALIZED_REGEX = r"[\s\S]*/dht WAN endpoint[\s\S]*"

    I2P_DHT_ADVERTIZE_WAIT_PERIOD = 30
    I2P_TUNNEL_HEALING_PERIOD = 10
    # TEST_PAGE_BODY = b"<html><body>" + b" " * 2**20 + b"</body></html>\n"
    TEST_PAGE_BODY = "<html><body>" + "<testbody>" + "</body></html>\n"

    INJECTOR_CERT_PATH = ""  # will be filled during setup
    INJECTOR_CERTIFICATE = """
-----BEGIN CERTIFICATE-----
MIICyTCCAbGgAwIBAgIGAWwvE3jIMA0GCSqGSIb3DQEBCwUAMBQxEjAQBgNVBAMM
CWxvY2FsaG9zdDAeFw0xOTA3MjQxNjE4MjFaFw0zNDA3MjIxNjE4MjFaMBQxEjAQ
BgNVBAMMCWxvY2FsaG9zdDCCASIwDQYJKoZIhvcNAQEBBQADggEPADCCAQoCggEB
AOQ6tX1fh1JQJGMEpgEaqFdVpl2Jz39s+3pFJAHRQMxvQa1a4pGwlc4smrhh8Y2Z
Kli8zhIzFPATZ3ipdBwnLBBUnDqpZWEqsKdBGGJghM+8EitXJwtSWjR2qqZcz3Xz
60MKt2S2IeL6L3/HtHM1bN93Xo3hQK/WYDQ6BEeLd6JSsns1mwwccTStu/kc3Y2E
IXPh1otQ624QXb9szIdwQw7vzi0saXONdaFFbpRyoa6KKCEC7iHHfUbEhCSRpL8Y
Mrl5z9mKqA8y+5tl3jzTHRtYE4SVG60pmd9nMQ33ue8m5ADq5Bd8Jg2qOmmg0KNF
V1RHB3pljMGco6eP9zmb3jsCAwEAAaMhMB8wHQYDVR0OBBYEFMCGT2KEmo4kM08C
E/rv/BbnmVfnMA0GCSqGSIb3DQEBCwUAA4IBAQBWxR7x1vADpkpVRzNxicLgd0CY
itmhEWtRQp9kE33O5BjRlHQ5TTA0WBp8Nc3c5ZZ1qAnQx3tXVZ7W1QY2XjiQpsPE
hFcPsAtFLP+kpDEFPi39iFv4gunR4M1zReCDTGTJ48bLtqONZ9XgJ7obW8r+TjuJ
yI/i11NWUwKldg0NevF1Bkddbhpt7PJHUpSSbwr3GJOKHfRw9ZaX6P86MVcJd0Ta
AzZPXqk+2eab43GbbD6keXRGIufMThKGyrRX+9aIaV3tx3uWAOfWVmlzf9w3gV3D
lmjPSOXmUsOLk0PFwoy7O7n9zJKNrUy1N2O+j0tH5HVXOnSjpS8aNrMtpfHS
-----END CERTIFICATE-----
"""
