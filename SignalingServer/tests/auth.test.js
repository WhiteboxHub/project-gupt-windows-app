const { describe, it, before, after, beforeEach } = require('node:test');
const assert = require('node:assert/strict');
const http = require('node:http');

const { server: signalingServer, isValidJwt, getWblRequestTimeoutMs } = require('../server');

function makeJwt(payloadOverrides = {}) {
    const header = Buffer.from(JSON.stringify({ alg: 'HS256', typ: 'JWT' })).toString('base64url');
    const rawPayload = {
        sub: 'user@example.com',
        exp: Math.floor(Date.now() / 1000) + 3600,
        ...payloadOverrides,
    };
    if (payloadOverrides.sub === undefined && Object.prototype.hasOwnProperty.call(payloadOverrides, 'sub')) {
        delete rawPayload.sub;
    }
    if (payloadOverrides.exp === undefined && Object.prototype.hasOwnProperty.call(payloadOverrides, 'exp')) {
        delete rawPayload.exp;
    }
    const payload = Buffer.from(JSON.stringify(rawPayload)).toString('base64url');
    const sig = Buffer.from('mock-signature').toString('base64url');
    return `${header}.${payload}.${sig}`;
}

function listenServer(srv) {
    return new Promise((resolve) => {
        srv.listen(0, '127.0.0.1', () => {
            const addr = srv.address();
            resolve(`http://127.0.0.1:${addr.port}`);
        });
    });
}

function closeServer(srv) {
    return new Promise((resolve) => {
        srv.close(() => resolve());
    });
}

async function postJson(baseUrl, path, body, rawBody = null, method = 'POST') {
    const res = await fetch(`${baseUrl}${path}`, {
        method,
        headers: { 'Content-Type': 'application/json' },
        body: method === 'GET' ? undefined : (rawBody !== null ? rawBody : JSON.stringify(body)),
    });
    const text = await res.text();
    let json = null;
    try {
        json = JSON.parse(text);
    } catch {
        // leave null
    }
    return { status: res.status, json, text };
}

describe('POST /auth/login proxy', () => {
    let signalingBaseUrl;
    let mockWblServer;
    let mockWblUrl;
    let wblHandler;
    let recordedWblRequests;

    before(async () => {
        signalingBaseUrl = await listenServer(signalingServer);
        mockWblServer = http.createServer((req, res) => {
            const chunks = [];
            req.on('data', (c) => chunks.push(c));
            req.on('end', () => {
                const bodyText = Buffer.concat(chunks).toString('utf8');
                recordedWblRequests.push({
                    method: req.method,
                    url: req.url,
                    headers: req.headers,
                    body: bodyText,
                });
                res.setHeader('Content-Type', 'application/json');
                wblHandler(req, res, bodyText);
            });
        });
        mockWblUrl = await listenServer(mockWblServer);
    });

    after(async () => {
        await closeServer(mockWblServer);
        await closeServer(signalingServer);
    });

    beforeEach(() => {
        process.env.WBL_API_URL = mockWblUrl;
        delete process.env.WBL_REQUEST_TIMEOUT_MS;
        recordedWblRequests = [];
        wblHandler = (_req, res) => {
            res.writeHead(404);
            res.end(JSON.stringify({ detail: 'Not mocked' }));
        };
    });

    it('1. Active Candidate - Success and sends Bearer token to /api/user_role and /api/candidates/:id', async () => {
        const jwt = makeJwt({ sub: 'cand@example.com', role: 'candidate' });
        wblHandler = (req, res) => {
            if (req.method === 'POST' && req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({
                    access_token: jwt,
                    token_type: 'bearer',
                    team: 'qa_team',
                    login_count: 5,
                    candidate_id: 101,
                }));
                return;
            }
            if (req.method === 'GET' && req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({
                    role: 'candidate',
                    is_admin: false,
                    is_employee: false,
                    status: 'active',
                }));
                return;
            }
            if (req.method === 'GET' && req.url === '/api/candidates/101') {
                res.writeHead(200);
                res.end(JSON.stringify({ id: 101, status: 'active' }));
            }
        };

        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'cand@example.com',
            password: 'Secret@123',
        });

        assert.equal(result.status, 200);
        assert.equal(result.json.access_token, jwt);
        assert.equal(result.json.token_type, 'bearer');
        assert.equal(result.json.role, 'candidate');
        assert.equal(result.json.team, 'qa_team');
        assert.equal(result.json.candidate_id, 101);

        assert.equal(recordedWblRequests.length, 3);
        assert.equal(recordedWblRequests[0].headers['content-type'], 'application/x-www-form-urlencoded');
        const params = new URLSearchParams(recordedWblRequests[0].body);
        assert.equal(params.get('username'), 'cand@example.com');
        assert.equal(params.get('password'), 'Secret@123');
        assert.equal(recordedWblRequests[1].url, '/api/user_role');
        assert.equal(recordedWblRequests[1].headers.authorization, `Bearer ${jwt}`);
        assert.equal(recordedWblRequests[2].url, '/api/candidates/101');
        assert.equal(recordedWblRequests[2].headers.authorization, `Bearer ${jwt}`);
    });

    it('2. Active Employee with status 1 - Success (and does not expose employee PII)', async () => {
        const jwt = makeJwt({ sub: 'emp@example.com', role: 'employee', is_employee: true });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({
                    access_token: jwt,
                    token_type: 'bearer',
                    team: 'eng',
                    candidate_id: null,
                }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({
                    role: 'employee',
                    is_admin: false,
                    is_employee: true,
                    status: 'active',
                }));
                return;
            }
            if (req.url === '/api/employees/search?query=emp%40example.com') {
                res.writeHead(200);
                res.end(JSON.stringify([
                    {
                        id: 42,
                        name: 'Emp User',
                        email: 'EMP@EXAMPLE.COM',
                        phone: '555-0199',
                        aadhaar: '9999-8888-7777',
                        status: 1,
                    },
                ]));
            }
        };

        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'emp@example.com',
            password: 'Password1!',
        });

        assert.equal(result.status, 200);
        assert.equal(result.json.access_token, jwt);
        assert.equal(result.json.role, 'employee');
        assert.equal(result.json.candidate_id, null);
        assert.equal(result.json.phone, undefined);
        assert.equal(result.json.aadhaar, undefined);
        assert.equal(recordedWblRequests.length, 3);
        assert.equal(recordedWblRequests[1].headers.authorization, `Bearer ${jwt}`);
        assert.equal(recordedWblRequests[2].url, '/api/employees/search?query=emp%40example.com');
        assert.equal(recordedWblRequests[2].headers.authorization, `Bearer ${jwt}`);
    });

    it('3. Active Admin - Success', async () => {
        const jwt = makeJwt({ sub: 'admin', role: 'admin', is_admin: true, is_employee: true });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({
                    access_token: jwt,
                    token_type: 'bearer',
                    team: 'default_team',
                    candidate_id: null,
                }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({
                    role: 'admin',
                    is_admin: true,
                    is_employee: true,
                    status: 'active',
                }));
            }
        };

        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'admin',
            password: 'AdminPassword',
        });

        assert.equal(result.status, 200);
        assert.equal(result.json.access_token, jwt);
        assert.equal(result.json.role, 'admin');
    });

    it('4. Guest - Rejected without returning JWT', async () => {
        const jwt = makeJwt({ sub: 'guest@example.com', role: 'guest' });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer', candidate_id: 200 }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({
                    role: 'guest',
                    is_admin: false,
                    is_employee: false,
                    status: 'active',
                }));
            }
        };

        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'guest@example.com',
            password: 'Password1!',
        });

        assert.equal(result.status, 403);
        assert.equal(result.json.access_token, undefined);
        assert.match(result.json.error, /guest/i);
    });

    it('5. Inactive Candidate - Rejected (via /api/user_role status=inactive and via /api/login 403)', async () => {
        const jwt = makeJwt({ sub: 'inact_cand@example.com', role: 'candidate' });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer', candidate_id: 102 }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({ role: 'candidate', is_admin: false, is_employee: false, status: 'inactive' }));
            }
        };

        const viaRole = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'inact_cand@example.com',
            password: 'Password1!',
        });
        assert.equal(viaRole.status, 403);
        assert.equal(viaRole.json.access_token, undefined);

        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(403);
                res.end(JSON.stringify({ detail: 'Candidate account is inactive. Please contact Recruiting at +1 925-557-1053.' }));
            }
        };

        const viaLogin = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'inact_cand@example.com',
            password: 'Password1!',
        });
        assert.equal(viaLogin.status, 403);
        assert.equal(viaLogin.json.access_token, undefined);
        assert.doesNotMatch(viaLogin.json.error, /925-557-1053/);
    });

    it('6. Closed Candidate - Rejected (both via /api/candidates/:id=closed and via /api/user_role=closed)', async () => {
        const jwt = makeJwt({ sub: 'closed_cand@example.com', role: 'candidate' });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer', candidate_id: 103 }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({ role: 'candidate', is_admin: false, is_employee: false, status: 'active' }));
                return;
            }
            if (req.url === '/api/candidates/103') {
                res.writeHead(200);
                res.end(JSON.stringify({ id: 103, status: 'closed' }));
            }
        };

        const res1 = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'closed_cand@example.com',
            password: 'Password1!',
        });
        assert.equal(res1.status, 403);
        assert.equal(res1.json.access_token, undefined);

        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer', candidate_id: 103 }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({ role: 'candidate', is_admin: false, is_employee: false, status: 'closed' }));
            }
        };

        const res2 = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'closed_cand@example.com',
            password: 'Password1!',
        });
        assert.equal(res2.status, 403);
        assert.equal(res2.json.access_token, undefined);
    });

    it('7. Inactive Employee - Rejected', async () => {
        const jwt = makeJwt({ sub: 'inact_emp@example.com', role: 'employee' });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer' }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({ role: 'employee', is_admin: false, is_employee: true, status: 'inactive' }));
            }
        };

        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'inact_emp@example.com',
            password: 'Password1!',
        });
        assert.equal(result.status, 403);
        assert.equal(result.json.access_token, undefined);
    });

    it('8. Inactive Admin - Rejected (even when /api/login returned 200)', async () => {
        const jwt = makeJwt({ sub: 'admin', role: 'admin', is_admin: true });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer' }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({ role: 'admin', is_admin: true, is_employee: true, status: 'inactive' }));
            }
        };

        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'admin',
            password: 'AdminPassword',
        });
        assert.equal(result.status, 403);
        assert.equal(result.json.access_token, undefined);
    });

    it('9. Invalid credentials - Rejected', async () => {
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(404);
                res.end(JSON.stringify({ detail: 'Invalid username or password.' }));
            }
        };

        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'wrong@example.com',
            password: 'badpassword',
        });
        assert.equal(result.status, 401);
        assert.equal(result.json.access_token, undefined);
    });

    it('10. WBL login service unavailable (503, unreachable, and missing WBL_API_URL)', async () => {
        wblHandler = (_req, res) => {
            res.writeHead(503);
            res.end(JSON.stringify({ detail: 'Database down' }));
        };
        const res503 = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'user@example.com',
            password: 'Password1!',
        });
        assert.equal(res503.status, 503);
        assert.doesNotMatch(res503.json.error, /Database down/);

        process.env.WBL_API_URL = 'http://127.0.0.1:1';
        const resUnreachable = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'user@example.com',
            password: 'Password1!',
        });
        assert.equal(resUnreachable.status, 503);

        delete process.env.WBL_API_URL;
        const resUnconfigured = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'user@example.com',
            password: 'Password1!',
        });
        assert.equal(resUnconfigured.status, 503);
    });

    it('11. WBL user-role service unavailable - Rejected without returning JWT', async () => {
        const jwt = makeJwt({ sub: 'emp@example.com', role: 'employee' });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer' }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(503);
                res.end(JSON.stringify({ detail: 'Redis/DB timeout' }));
            }
        };

        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'emp@example.com',
            password: 'Password1!',
        });
        assert.equal(result.status, 503);
        assert.equal(result.json.access_token, undefined);
    });

    it('12. Missing or malformed request fields - Rejected with 400/405/413', async () => {
        const missingPassword = await postJson(signalingBaseUrl, '/auth/login', { username: 'a@b.com' });
        assert.equal(missingPassword.status, 400);

        const blankUsername = await postJson(signalingBaseUrl, '/auth/login', { username: '   ', password: '123' });
        assert.equal(blankUsername.status, 400);

        const badJson = await postJson(signalingBaseUrl, '/auth/login', null, '{bad-json');
        assert.equal(badJson.status, 400);

        const arrayJson = await postJson(signalingBaseUrl, '/auth/login', null, '["a","b"]');
        assert.equal(arrayJson.status, 400);

        const wrongMethod = await postJson(signalingBaseUrl, '/auth/login', null, null, 'GET');
        assert.equal(wrongMethod.status, 405);

        const hugeBody = await postJson(signalingBaseUrl, '/auth/login', null, 'x'.repeat(20 * 1024));
        assert.equal(hugeBody.status, 413);
    });

    it('13. Missing or invalid JWT from WBL /api/login (including missing exp and missing sub) - Rejected', async () => {
        const badTokens = [
            undefined,
            '',
            'not-a-jwt',
            makeJwt({ exp: Math.floor(Date.now() / 1000) - 60 }),
            makeJwt({ exp: undefined }),
            makeJwt({ sub: undefined }),
            makeJwt({ sub: '   ' }),
        ];
        for (const badToken of badTokens) {
            assert.equal(isValidJwt(badToken), false);
            wblHandler = (req, res) => {
                if (req.url === '/api/login') {
                    res.writeHead(200);
                    res.end(JSON.stringify({ access_token: badToken, token_type: 'bearer' }));
                }
            };
            const result = await postJson(signalingBaseUrl, '/auth/login', {
                username: 'emp@example.com',
                password: 'Password1!',
            });
            assert.equal(result.status, 502);
            assert.equal(result.json.access_token, undefined);
        }
    });

    it('14. Unexpected user-role response - Rejected without returning JWT', async () => {
        const jwt = makeJwt({ sub: 'user@example.com' });

        // Missing status
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer' }));
                return;
            }
            res.writeHead(200);
            res.end(JSON.stringify({ role: 'employee' }));
        };
        const missingStatus = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'user@example.com',
            password: 'Password1!',
        });
        assert.equal(missingStatus.status, 502);
        assert.equal(missingStatus.json.access_token, undefined);

        // Unsupported role
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer' }));
                return;
            }
            res.writeHead(200);
            res.end(JSON.stringify({ role: 'super_moderator', status: 'active' }));
        };
        const unsupportedRole = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'user@example.com',
            password: 'Password1!',
        });
        assert.equal(unsupportedRole.status, 403);
        assert.equal(unsupportedRole.json.access_token, undefined);

        // Inconsistent flags
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer' }));
                return;
            }
            res.writeHead(200);
            res.end(JSON.stringify({ role: 'admin', is_admin: false, status: 'active' }));
        };
        const inconsistentFlags = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'user@example.com',
            password: 'Password1!',
        });
        assert.equal(inconsistentFlags.status, 502);
        assert.equal(inconsistentFlags.json.access_token, undefined);
    });

    it('15. Existing SignalingServer routes (/health, /register, /join) remain intact', async () => {
        const health = await postJson(signalingBaseUrl, '/health', null, null, 'GET');
        assert.equal(health.status, 200);
        assert.equal(health.json.status, 'healthy');

        const reg = await postJson(signalingBaseUrl, '/register', null, null, 'GET');
        assert.equal(reg.status, 200);
        assert.equal(typeof reg.json.sessionId, 'string');

        const join = await postJson(signalingBaseUrl, `/join?id=${reg.json.sessionId}`, null, null, 'GET');
        assert.equal(join.status, 200);
        assert.ok(join.json.hostIp);
    });

    it('16. EmployeeORM status 0 while AuthUser status is active - Rejected without JWT', async () => {
        const jwt = makeJwt({ sub: 'emp0@example.com', role: 'employee' });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer' }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({ role: 'employee', is_admin: false, is_employee: true, status: 'active' }));
                return;
            }
            if (req.url === '/api/employees/search?query=emp0%40example.com') {
                res.writeHead(200);
                res.end(JSON.stringify([{ id: 7, email: 'emp0@example.com', status: 0 }]));
            }
        };

        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'emp0@example.com',
            password: 'Password1!',
        });
        assert.equal(result.status, 403);
        assert.equal(result.json.access_token, undefined);
    });

    it('17. Missing Employee record - Rejected without JWT', async () => {
        const jwt = makeJwt({ sub: 'missing@example.com', role: 'employee' });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer' }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({ role: 'employee', is_admin: false, is_employee: true, status: 'active' }));
                return;
            }
            if (req.url.startsWith('/api/employees/search')) {
                res.writeHead(200);
                res.end(JSON.stringify([{ id: 8, email: 'other@example.com', status: 1 }]));
            }
        };

        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'missing@example.com',
            password: 'Password1!',
        });
        assert.equal(result.status, 403);
        assert.equal(result.json.access_token, undefined);
    });

    it('18. Employee lookup unavailable - Rejected without JWT', async () => {
        const jwt = makeJwt({ sub: 'emp@example.com', role: 'employee' });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer' }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({ role: 'employee', is_admin: false, is_employee: true, status: 'active' }));
                return;
            }
            if (req.url.startsWith('/api/employees/search')) {
                res.writeHead(503);
                res.end(JSON.stringify({ detail: 'Employees lookup failed' }));
            }
        };

        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'emp@example.com',
            password: 'Password1!',
        });
        assert.equal(result.status, 503);
        assert.equal(result.json.access_token, undefined);
    });

    it('19. Strict role validation - Admin missing is_admin:true, Employee missing is_employee:true, Candidate inconsistent flags - Rejected', async () => {
        const jwt = makeJwt({ sub: 'user@example.com' });
        const invalidPayloads = [
            { role: 'admin', is_employee: true, status: 'active' },
            { role: 'employee', is_admin: false, status: 'active' },
            { role: 'employee', is_employee: true, is_admin: true, status: 'active' },
            { role: 'candidate', is_admin: false, is_employee: true, status: 'active' },
            { role: 'candidate', is_admin: true, is_employee: false, status: 'active' },
            { role: 'candidate', status: 'active' },
        ];

        for (const rolePayload of invalidPayloads) {
            wblHandler = (req, res) => {
                if (req.url === '/api/login') {
                    res.writeHead(200);
                    res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer', candidate_id: 101 }));
                    return;
                }
                res.writeHead(200);
                res.end(JSON.stringify(rolePayload));
            };
            const result = await postJson(signalingBaseUrl, '/auth/login', {
                username: 'user@example.com',
                password: 'Password1!',
            });
            assert.equal(result.status, 502);
            assert.equal(result.json.access_token, undefined);
        }
    });

    it('20. Timeout configuration enforces minimum 1000ms and defaults to 10000ms', async () => {
        delete process.env.WBL_REQUEST_TIMEOUT_MS;
        assert.equal(getWblRequestTimeoutMs(), 10000);

        process.env.WBL_REQUEST_TIMEOUT_MS = 'not-a-number';
        assert.equal(getWblRequestTimeoutMs(), 10000);

        process.env.WBL_REQUEST_TIMEOUT_MS = '-5';
        assert.equal(getWblRequestTimeoutMs(), 1000);

        process.env.WBL_REQUEST_TIMEOUT_MS = '0';
        assert.equal(getWblRequestTimeoutMs(), 1000);

        process.env.WBL_REQUEST_TIMEOUT_MS = '250';
        assert.equal(getWblRequestTimeoutMs(), 1000);

        process.env.WBL_REQUEST_TIMEOUT_MS = '4500';
        assert.equal(getWblRequestTimeoutMs(), 4500);

        // Verify negative timeout env does not crash fetch / AbortSignal.timeout during /auth/login
        process.env.WBL_REQUEST_TIMEOUT_MS = '-10';
        const jwt = makeJwt({ sub: 'admin', role: 'admin', is_admin: true });
        wblHandler = (req, res) => {
            if (req.url === '/api/login') {
                res.writeHead(200);
                res.end(JSON.stringify({ access_token: jwt, token_type: 'bearer' }));
                return;
            }
            if (req.url === '/api/user_role') {
                res.writeHead(200);
                res.end(JSON.stringify({ role: 'admin', is_admin: true, is_employee: true, status: 'active' }));
            }
        };
        const result = await postJson(signalingBaseUrl, '/auth/login', {
            username: 'admin',
            password: 'AdminPassword',
        });
        assert.equal(result.status, 200);
    });
});
