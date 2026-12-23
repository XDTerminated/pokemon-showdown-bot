"""The ONE HTTP fetcher (Step 4, Q19): replay downloads in session.py and the
corpus scraper (tools/data/scrape_replays.py) used to carry two 429-retry loops.

fetch_bytes(url) GETs the url and returns the body; None on 404; raises the
last error once `retries` attempts are spent. 429 / 5xx and network or
timeout errors back off (2 s doubling, Retry-After honoured when the server
sends seconds). `validate(body)` lets the caller treat a bad body (truncated
JSON) as one more retryable failure; `throttle()` runs before every attempt
(rate pacing); `log(msg)` reports each back-off.
"""
import time
import urllib.error
import urllib.request

USER_AGENT = "Mozilla/5.0 pokemon-showdown-bot tools"
RETRYABLE = (429, 500, 502, 503, 504)


def fetch_bytes(url, *, retries=3, timeout=30, user_agent=USER_AGENT, validate=None,
                throttle=None, log=None):
    backoff = 2.0
    last = None
    for attempt in range(retries):
        if throttle:
            throttle()
        req = urllib.request.Request(url, headers={"User-Agent": user_agent})
        delay = backoff
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                body = resp.read()
            if validate:
                validate(body)
            return body
        except urllib.error.HTTPError as e:
            if e.code == 404:
                return None
            last = e
            if e.code not in RETRYABLE:
                raise
            if e.code == 429 and e.headers is not None:
                ra = e.headers.get("Retry-After")
                if ra and ra.strip().isdigit():
                    delay = max(delay, float(ra.strip()))
        except Exception as e:  # URLError, TimeoutError, the validator's error
            last = e
        if attempt < retries - 1:
            if log:
                log(f"{type(last).__name__} on {url}, backing off {delay:.0f}s")
            time.sleep(delay)
            backoff *= 2
    raise last
