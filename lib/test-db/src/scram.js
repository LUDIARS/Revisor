import { createHash, createHmac, pbkdf2Sync, randomBytes } from 'node:crypto';

/**
 * SCRAM-SHA-256 verifier for a printable-ASCII password, so `ALTER ROLE ... PASSWORD`
 * never sends the plain password to the server (or its log).
 */
export function scramVerifier(password, { salt = randomBytes(16), iterations = 4096 } = {}) {
  if (!/^[\x21-\x7e]{16,}$/.test(password)) throw new Error('password must be at least 16 printable ASCII characters without spaces');
  const salted = pbkdf2Sync(password, salt, iterations, 32, 'sha256');
  const clientKey = createHmac('sha256', salted).update('Client Key').digest();
  const storedKey = createHash('sha256').update(clientKey).digest();
  const serverKey = createHmac('sha256', salted).update('Server Key').digest();
  return `SCRAM-SHA-256$${iterations}:${salt.toString('base64')}$${storedKey.toString('base64')}:${serverKey.toString('base64')}`;
}
