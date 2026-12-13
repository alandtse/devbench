// Every tool list is fetched live (never cached), so the bridge never drifts from
// whatever DLL build is actually running.

import { resolveBaseUrl, type Target } from "./runtime.js";
import { fetchToolJson, GameUnavailableError } from "./rest-policy.js";

interface DevbenchToolDescriptor {
  name: string;
  description: string;
  inputSchema: Record<string, unknown>;
  readOnly?: boolean;
}

interface DevbenchToolsResponse {
  tools: DevbenchToolDescriptor[];
  mcp_bridge?: unknown;
}

export { GameUnavailableError };

// A stale/wrong port can accept the connection but never respond; bound how long
// a call waits before treating it as unreachable rather than hanging indefinitely.
const FETCH_TIMEOUT_MS = 30_000;

// devbench's HTTP server holds one worker per open connection, idle keep-alive included,
// and every open Claude session runs its own bridge. The tool-list poll's requests close
// their connection so an idle bridge holds no worker between polls; tool calls keep theirs.
const CLOSE_AFTER: RequestInit = { headers: { Connection: "close" } };

function resolveBaseUrlOrThrowUnavailable(target: Target): string {
  try {
    return resolveBaseUrl(target);
  } catch (e) {
    throw new GameUnavailableError(
      `runtime discovery failed for ${target.label}: ${(e as Error).message}`,
    );
  }
}

async function fetchJson(url: string, init?: RequestInit): Promise<unknown> {
  let res: Response;
  try {
    res = await fetch(url, {
      ...init,
      signal: AbortSignal.timeout(FETCH_TIMEOUT_MS),
    });
  } catch (e) {
    throw new GameUnavailableError(
      `devbench not reachable at ${url}: ${(e as Error).message}`,
    );
  }
  const body: unknown = await res.json().catch(() => undefined);
  if (!res.ok) {
    const message =
      (body as { error?: string } | undefined)?.error ?? res.statusText;
    throw new Error(`devbench returned ${res.status}: ${message}`);
  }
  return body;
}

export async function listTools(
  target: Target,
): Promise<DevbenchToolDescriptor[]> {
  const base = resolveBaseUrlOrThrowUnavailable(target);
  const body = (await fetchJson(
    `${base}/api/tools`,
    CLOSE_AFTER,
  )) as DevbenchToolsResponse;
  if (!Array.isArray(body.tools)) {
    throw new Error(`devbench /api/tools response missing a "tools" array`);
  }
  return body.tools;
}

interface DevbenchHealth {
  /** The game process that answered; a new one means the game restarted. */
  pid?: number;
  [key: string]: unknown;
}

/** GET /api/health: devbench's liveness probe, answered off the game's main thread. */
export async function health(target: Target): Promise<DevbenchHealth> {
  const base = resolveBaseUrlOrThrowUnavailable(target);
  return (await fetchJson(`${base}/api/health`, CLOSE_AFTER)) as DevbenchHealth;
}

export async function callTool(
  target: Target,
  name: string,
  args: Record<string, unknown>,
  restTimeoutMs?: number,
): Promise<unknown> {
  const base = resolveBaseUrlOrThrowUnavailable(target);
  return fetchToolJson(
    `${base}/api/tool/${encodeURIComponent(name)}`,
    {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(args ?? {}),
    },
    restTimeoutMs,
  );
}
