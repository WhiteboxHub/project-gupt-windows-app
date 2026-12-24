const WebSocket = require('ws');
const { v4: uuidv4 } = require('uuid');
const http = require('http');
const url = require('url');

const port = process.env.PORT || 8080;
const ALLOWED_ROLES = new Set(['candidate', 'employee', 'admin']);
const MAX_AUTH_BODY_BYTES = 16 * 1024;
const DEFAULT_WBL_REQUEST_TIMEOUT_MS = 10000;
const MIN_WBL_REQUEST_TIMEOUT_MS = 1000;

function getWblRequestTimeoutMs() {
    const raw = (process.env.WBL_REQUEST_TIMEOUT_MS ?? '').toString().trim();
    if (!raw) return DEFAULT_WBL_REQUEST_TIMEOUT_MS;
    const parsed = Number(raw);
    if (!Number.isFinite(parsed)) return DEFAULT_WBL_REQUEST_TIMEOUT_MS;
    return Math.max(MIN_WBL_REQUEST_TIMEOUT_MS, parsed);
}

function getWblApiUrl() {
    const raw = (process.env.WBL_API_URL || '').trim().replace(/\/+$/, '');
    if (!raw) return null;
    try {
        const parsed = new URL(raw);
        if (parsed.protocol !== 'http:' && parsed.protocol !== 'https:') return null;
        return raw;
    } catch {
        return null;
    }
}

function isPlainObject(val) {
    return val !== null && typeof val === 'object' && !Array.isArray(val);
}

function parseValidJwt(token) {
    if (typeof token !== 'string' || !token.trim()) return null;
    const parts = token.split('.');
    if (parts.length !== 3) return null;
    const b64url = /^[A-Za-z0-9_-]+$/;
    if (!parts.every((p) => p.length > 0 && b64url.test(p))) return null;
    try {
        const payload = JSON.parse(Buffer.from(parts[1], 'base64url').toString('utf8'));
        if (!isPlainObject(payload)) return null;
        if (typeof payload.sub !== 'string' || !payload.sub.trim()) return null;
        if (typeof payload.exp !== 'number' || !Number.isFinite(payload.exp)) return null;
        if (payload.exp * 1000 <= Date.now()) return null;
        return payload;
    } catch {
        return null;
    }
}

function isValidJwt(token) {
    return parseValidJwt(token) !== null;
}

function sendJson(res, statusCode, payload) {
    res.writeHead(statusCode);
    res.end(JSON.stringify(payload));
}

function readJsonBody(req, maxBytes = MAX_AUTH_BODY_BYTES) {
    return new Promise((resolve, reject) => {
        let totalBytes = 0;
        const chunks = [];
        let settled = false;

        req.on('data', (chunk) => {
            if (settled) return;
            totalBytes += chunk.length;
            if (totalBytes > maxBytes) {
                settled = true;
                req.pause();
                reject({ statusCode: 413, error: 'Request body too large.' });
                return;
            }
            chunks.push(chunk);
        });

        req.on('end', () => {
            if (settled) return;
            settled = true;
            try {
                const raw = Buffer.concat(chunks).toString('utf8');
                const parsed = JSON.parse(raw);
                if (!isPlainObject(parsed)) {
                    reject({ statusCode: 400, error: 'Invalid JSON request body.' });
                    return;
                }
                resolve(parsed);
            } catch {
                reject({ statusCode: 400, error: 'Invalid JSON request body.' });
            }
        });

        req.on('error', () => {
            if (settled) return;
            settled = true;
            reject({ statusCode: 400, error: 'Failed to read request body.' });
        });
    });
}

async function fetchWblJson(targetUrl, options) {
    let response;
    try {
        response = await fetch(targetUrl, {
            ...options,
            redirect: 'manual',
            signal: AbortSignal.timeout(getWblRequestTimeoutMs()),
        });
    } catch {
        return { networkError: true };
    }

    if (response.status >= 300 && response.status < 400) {
        return { status: response.status, redirectError: true };
    }

    let data = null;
    let parseError = false;
    try {
        const text = await response.text();
        data = text ? JSON.parse(text) : null;
    } catch {
        parseError = true;
    }

    return { status: response.status, data, parseError };
}

function mapWblLoginFailure(status) {
    if (status === 404) return { statusCode: 401, error: 'Invalid username or password.' };
    if (status === 401) return { statusCode: 401, error: 'Authentication failed or account is inactive.' };
    if (status === 403) return { statusCode: 403, error: 'Account is not eligible to access Gupt.' };
    if (status === 429) return { statusCode: 429, error: 'Too many login attempts. Please try again later.' };
    if (status >= 500) return { statusCode: 503, error: 'Authentication service is temporarily unavailable.' };
    return { statusCode: 502, error: 'Unexpected response from authentication service.' };
}

async function handleAuthLogin(req, res) {
    if (req.method === 'OPTIONS') {
        res.setHeader('Access-Control-Allow-Methods', 'GET, POST, OPTIONS');
        res.setHeader('Access-Control-Allow-Headers', 'Content-Type, Authorization');
        res.writeHead(204);
        res.end();
        return;
    }

    if (req.method !== 'POST') {
        sendJson(res, 405, { error: 'Method not allowed.' });
        return;
    }

    const wblApiUrl = getWblApiUrl();
    if (!wblApiUrl) {
        console.error('[AUTH LOGIN] WBL_API_URL is missing or invalid.');
        sendJson(res, 503, { error: 'Authentication service is not configured.' });
        return;
    }

    let body;
    try {
        body = await readJsonBody(req);
    } catch (err) {
        if (err && err.statusCode === 413) {
            res.setHeader('Connection', 'close');
            res.on('finish', () => req.destroy());
        }
        sendJson(res, err.statusCode || 400, { error: err.error || 'Invalid request body.' });
        return;
    }

    const username = typeof body.username === 'string' ? body.username.trim() : '';
    const password = typeof body.password === 'string' ? body.password : '';

    if (!username || !password || username.length > 256 || password.length > 512) {
        sendJson(res, 400, { error: 'Username and password are required.' });
        return;
    }

    // 1. Authenticate credentials against WBL POST /api/login
    const formBody = new URLSearchParams({
        grant_type: 'password',
        username,
        password,
    }).toString();

    const loginResult = await fetchWblJson(`${wblApiUrl}/api/login`, {
        method: 'POST',
        headers: {
            'Content-Type': 'application/x-www-form-urlencoded',
            'Accept': 'application/json',
        },
        body: formBody,
    });

    if (loginResult.networkError || loginResult.redirectError) {
        console.error('[AUTH LOGIN] WBL /api/login unreachable.');
        sendJson(res, 503, { error: 'Authentication service is temporarily unavailable.' });
        return;
    }

    if (loginResult.status !== 200) {
        const mapped = mapWblLoginFailure(loginResult.status);
        sendJson(res, mapped.statusCode, { error: mapped.error });
        return;
    }

    if (loginResult.parseError || !isPlainObject(loginResult.data)) {
        sendJson(res, 502, { error: 'Unexpected response from authentication service.' });
        return;
    }

    const accessToken = loginResult.data.access_token;
    const tokenType = loginResult.data.token_type;
    const jwtPayload = parseValidJwt(accessToken);
    if (!jwtPayload || (tokenType !== undefined && String(tokenType).toLowerCase() !== 'bearer')) {
        sendJson(res, 502, { error: 'Invalid authentication token received.' });
        return;
    }

    // 2. Verify role and AuthUser status via WBL GET /api/user_role
    const roleResult = await fetchWblJson(`${wblApiUrl}/api/user_role`, {
        method: 'GET',
        headers: {
            'Authorization': `Bearer ${accessToken}`,
            'Accept': 'application/json',
        },
    });

    if (roleResult.networkError || roleResult.redirectError || roleResult.status >= 500) {
        console.error('[AUTH LOGIN] WBL /api/user_role unavailable.');
        sendJson(res, 503, { error: 'Authentication verification service is temporarily unavailable.' });
        return;
    }

    if (roleResult.status === 401 || roleResult.status === 404) {
        sendJson(res, 401, { error: 'Authentication token could not be verified.' });
        return;
    }

    if (roleResult.status !== 200 || roleResult.parseError || !isPlainObject(roleResult.data)) {
        sendJson(res, 502, { error: 'Unexpected response from authentication verification service.' });
        return;
    }

    const roleRaw = roleResult.data.role;
    const statusRaw = roleResult.data.status;
    if (typeof roleRaw !== 'string' || typeof statusRaw !== 'string') {
        sendJson(res, 502, { error: 'Unexpected user-role response.' });
        return;
    }

    const role = roleRaw.trim().toLowerCase();
    const accountStatus = statusRaw.trim().toLowerCase();

    if (role === 'guest') {
        sendJson(res, 403, { error: 'Guest accounts are not permitted.' });
        return;
    }

    if (!ALLOWED_ROLES.has(role)) {
        sendJson(res, 403, { error: 'Account role is not permitted.' });
        return;
    }

    const isRoleConsistent =
        (role === 'admin' && roleResult.data.is_admin === true) ||
        (role === 'employee' && roleResult.data.is_employee === true && roleResult.data.is_admin === false) ||
        (role === 'candidate' && roleResult.data.is_admin === false && roleResult.data.is_employee === false);

    if (!isRoleConsistent) {
        sendJson(res, 502, { error: 'Unexpected user-role response.' });
        return;
    }

    if (accountStatus !== 'active') {
        sendJson(res, 403, { error: 'Account is inactive or closed.' });
        return;
    }

    // 3. For employees, verify EmployeeORM.status === 1 via WBL GET /api/employees/search
    if (role === 'employee') {
        const normalizedSub = jwtPayload.sub.trim().toLowerCase();
        const empResult = await fetchWblJson(
            `${wblApiUrl}/api/employees/search?query=${encodeURIComponent(jwtPayload.sub.trim())}`,
            {
                method: 'GET',
                headers: {
                    'Authorization': `Bearer ${accessToken}`,
                    'Accept': 'application/json',
                    'Cache-Control': 'no-cache',
                },
            }
        );

        if (empResult.networkError || empResult.redirectError || empResult.status >= 500) {
            console.error('[AUTH LOGIN] WBL /api/employees/search unavailable.');
            sendJson(res, 503, { error: 'Employee verification service is temporarily unavailable.' });
            return;
        }

        if (empResult.status === 401 || empResult.status === 403 || empResult.status === 404) {
            sendJson(res, 403, { error: 'Employee account status could not be verified.' });
            return;
        }

        if (empResult.status !== 200 || empResult.parseError || !Array.isArray(empResult.data)) {
            sendJson(res, 502, { error: 'Unexpected employee verification response.' });
            return;
        }

        const matchedEmployee = empResult.data.find(
            (emp) => isPlainObject(emp) && typeof emp.email === 'string' && emp.email.trim().toLowerCase() === normalizedSub
        );

        if (!matchedEmployee) {
            sendJson(res, 403, { error: 'Employee account record not found.' });
            return;
        }

        const rawEmpStatus = matchedEmployee.status;
        const isEmployeeActive =
            rawEmpStatus !== null &&
            rawEmpStatus !== undefined &&
            rawEmpStatus !== '' &&
            typeof rawEmpStatus !== 'boolean' &&
            Number(rawEmpStatus) === 1;

        if (!isEmployeeActive) {
            sendJson(res, 403, { error: 'Inactive employee accounts are not permitted.' });
            return;
        }
    }

    // 4. For candidates, verify CandidateORM.status via WBL GET /api/candidates/{id}
    //    because WBL sets AuthUser.status='active' even when CandidateORM.status='closed'.
    let candidateId = null;
    if (role === 'candidate') {
        const rawCandidateId = loginResult.data.candidate_id;
        if (typeof rawCandidateId !== 'number' || !Number.isInteger(rawCandidateId) || rawCandidateId <= 0) {
            sendJson(res, 403, { error: 'Candidate account status could not be verified.' });
            return;
        }
        candidateId = rawCandidateId;

        const candResult = await fetchWblJson(`${wblApiUrl}/api/candidates/${candidateId}`, {
            method: 'GET',
            headers: {
                'Authorization': `Bearer ${accessToken}`,
                'Accept': 'application/json',
            },
        });

        if (candResult.networkError || candResult.redirectError || candResult.status >= 500) {
            console.error('[AUTH LOGIN] WBL /api/candidates unavailable.');
            sendJson(res, 503, { error: 'Candidate verification service is temporarily unavailable.' });
            return;
        }

        if (candResult.status === 401 || candResult.status === 403 || candResult.status === 404) {
            sendJson(res, 403, { error: 'Candidate account status could not be verified.' });
            return;
        }

        if (
            candResult.status !== 200 ||
            candResult.parseError ||
            !isPlainObject(candResult.data) ||
            typeof candResult.data.status !== 'string'
        ) {
            sendJson(res, 502, { error: 'Unexpected candidate verification response.' });
            return;
        }

        const candidateStatus = candResult.data.status.trim().toLowerCase();
        if (candidateStatus !== 'active') {
            sendJson(res, 403, { error: 'Closed or inactive candidate accounts are not permitted.' });
            return;
        }
    }

    console.log(`[AUTH LOGIN] Eligible user authenticated (role=${role}).`);
    sendJson(res, 200, {
        access_token: accessToken,
        token_type: 'bearer',
        role,
        team: typeof loginResult.data.team === 'string' ? loginResult.data.team : null,
        candidate_id: candidateId,
    });
}

// Store active sessions: sessionId -> { hostWs, clientWs, hostIp }
const sessions = new Map();

// Store relay sessions: sessionId -> { hostWs, clientWs }
const relaySessions = new Map();

// --- HTTP Server for native C++ clients (Easy fetch) ---
const server = http.createServer((req, res) => {
    const parsedUrl = url.parse(req.url, true);
    
    // CORS headers
    res.setHeader('Access-Control-Allow-Origin', '*');
    res.setHeader('Content-Type', 'application/json');

    const forwarded = req.headers['x-forwarded-for'];
    const clientIp = forwarded ? forwarded.split(',')[0] : req.socket.remoteAddress;

    if (parsedUrl.pathname === '/auth/login') {
        handleAuthLogin(req, res).catch((err) => {
            console.error(`[AUTH LOGIN ERROR] ${err && err.message ? err.message : 'Unexpected error'}`);
            if (!res.headersSent) {
                sendJson(res, 500, { error: 'Internal server error.' });
            } else {
                res.end();
            }
        });
        return;
    }

    if (parsedUrl.pathname === '/health' || parsedUrl.pathname === '/') {
        res.writeHead(200);
        res.end(JSON.stringify({ status: 'healthy', version: '1.2.0' }));
        return;
    }

    if (parsedUrl.pathname === '/register') {
        const hIp = clientIp;
        const sessionId = uuidv4().substring(0, 8);
        sessions.set(sessionId, { hostWs: null, clientWs: null, hostIp: hIp });
        console.log(`[HTTP REGISTER] Remote: ${clientIp} | ID: ${sessionId}`);
        res.writeHead(200);
        res.end(JSON.stringify({ sessionId }));
        return;
    }

    if (parsedUrl.pathname === '/join') {
        const sessionId = parsedUrl.query.id;
        console.log(`[HTTP JOIN] Client from ${clientIp} requesting Session ID: '${sessionId}'`);
        const session = sessions.get(sessionId);
        if (!session) {
            console.log(`[HTTP JOIN ERROR] Invalid Session ID: '${sessionId}'`);
            res.writeHead(404);
            res.end(JSON.stringify({ error: 'Invalid Session ID' }));
            return;
        }
        console.log(`[HTTP JOIN SUCCESS] Host IP: ${session.hostIp}`);
        res.writeHead(200);
        res.end(JSON.stringify({ hostIp: session.hostIp }));
        return;
    }

    res.writeHead(404);
    res.end('Not found');
});

// --- WebSocket Servers (manual upgrade to support path routing) ---
const signalingWss = new WebSocket.Server({ noServer: true });
const relayWss     = new WebSocket.Server({ noServer: true });

// Route upgrades based on path
server.on('upgrade', (request, socket, head) => {
    const pathname = url.parse(request.url).pathname;
    if (pathname === '/relay') {
        relayWss.handleUpgrade(request, socket, head, (ws) => {
            relayWss.emit('connection', ws, request);
        });
    } else {
        signalingWss.handleUpgrade(request, socket, head, (ws) => {
            signalingWss.emit('connection', ws, request);
        });
    }
});

// --- Relay WebSocket: transparent binary proxy between host and client ---
relayWss.on('connection', (ws, req) => {
    const parsedUrl = url.parse(req.url, true);
    const { role, session } = parsedUrl.query;

    if (!role || !session) {
        ws.close(1008, 'Missing role or session');
        return;
    }

    console.log(`[RELAY ${role.toUpperCase()}] Session: ${session}`);

    if (!relaySessions.has(session)) {
        relaySessions.set(session, { hostWs: null, clientWs: null });
    }
    const relay = relaySessions.get(session);

    if (role === 'host') {
        relay.hostWs = ws;
        ws.on('message', (data) => {
            if (relay.clientWs && relay.clientWs.readyState === WebSocket.OPEN) {
                relay.clientWs.send(data, { binary: true });
            }
        });
        ws.on('close', () => {
            if (relaySessions.has(session)) {
                relaySessions.get(session).hostWs = null;
            }
            console.log(`[RELAY HOST DISCONNECT] Session: ${session}`);
        });
    } else if (role === 'client') {
        relay.clientWs = ws;
        // Notify host that client joined via relay
        if (relay.hostWs && relay.hostWs.readyState === WebSocket.OPEN) {
            relay.hostWs.send(JSON.stringify({ type: 'client_relay_connected' }));
        }
        ws.on('message', (data) => {
            if (relay.hostWs && relay.hostWs.readyState === WebSocket.OPEN) {
                relay.hostWs.send(data, { binary: true });
            }
        });
        ws.on('close', () => {
            if (relaySessions.has(session)) {
                relaySessions.get(session).clientWs = null;
            }
            console.log(`[RELAY CLIENT DISCONNECT] Session: ${session}`);
        });
    }
});

// --- Signaling WebSocket: session handshake (existing logic) ---
function heartbeat() { this.isAlive = true; }

signalingWss.on('connection', (ws, req) => {
    ws.isAlive = true;
    ws.on('pong', heartbeat);

    const forwarded = req.headers['x-forwarded-for'];
    const clientIp = forwarded ? forwarded.split(',')[0] : req.socket.remoteAddress;
    console.log(`[WS CONNECT] New connection from ${clientIp}`);

    ws.on('message', (messageAsString) => {
        try {
            const data = JSON.parse(messageAsString);
            switch (data.type) {
                case 'register_host': {
                    const sessionId = uuidv4().substring(0, 8);
                    sessions.set(sessionId, { hostWs: ws, clientWs: null, hostIp: clientIp });
                    ws.sessionId = sessionId;
                    ws.role = 'host';
                    ws.send(JSON.stringify({ type: 'host_registered', sessionId }));
                    console.log(`[WS HOST REG] IP: ${clientIp} | ID: ${sessionId}`);
                    break;
                }
                case 'join_session': {
                    const { sessionId } = data;
                    const session = sessions.get(sessionId);
                    if (!session || (!session.hostWs && !session.hostIp)) {
                        ws.send(JSON.stringify({ type: 'error', message: 'Invalid Session' }));
                        return;
                    }
                    if (session.clientWs) {
                        ws.send(JSON.stringify({ type: 'error', message: 'Session active' }));
                        return;
                    }
                    session.clientWs = ws;
                    ws.sessionId = sessionId;
                    ws.role = 'client';
                    ws.send(JSON.stringify({ type: 'session_joined', hostIp: session.hostIp }));
                    if (session.hostWs) session.hostWs.send(JSON.stringify({ type: 'client_connected' }));
                    console.log(`[WS CLIENT JOIN] IP: ${clientIp} | ID: ${sessionId}`);
                    break;
                }
                case 'signal': {
                    const session = sessions.get(ws.sessionId);
                    if (!session) return;
                    const targetWs = (ws.role === 'host') ? session.clientWs : session.hostWs;
                    if (targetWs && targetWs.readyState === WebSocket.OPEN) {
                        targetWs.send(JSON.stringify({ type: 'signal', payload: data.payload }));
                    }
                    break;
                }
            }
        } catch (e) {
            console.error(`[WS ERROR] ${e.message}`);
        }
    });

    ws.on('close', () => {
        if (!ws.sessionId) return;
        const session = sessions.get(ws.sessionId);
        if (session) {
            const targetWs = (ws.role === 'host') ? session.clientWs : session.hostWs;
            if (targetWs && targetWs.readyState === WebSocket.OPEN) {
                targetWs.send(JSON.stringify({ type: 'peer_disconnected' }));
            }
            sessions.delete(ws.sessionId);
        }
    });
});

const interval = setInterval(() => {
    signalingWss.clients.forEach((ws) => {
        if (ws.isAlive === false) return ws.terminate();
        ws.isAlive = false;
        ws.ping();
    });
}, 30000);
if (typeof interval.unref === 'function') interval.unref();

signalingWss.on('close', () => clearInterval(interval));

if (require.main === module) {
    server.listen(port, () => {
        console.log(`[START] Gupt Signaling + Relay Server running on port ${port}`);
    });
}

module.exports = { server, isValidJwt, getWblRequestTimeoutMs };
