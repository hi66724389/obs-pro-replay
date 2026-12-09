import React, { useState } from 'react';

interface PinAuthModalProps {
  visible: boolean;
  errorText: string;
  onSubmitPin: (pin: string) => void;
}

export const PinAuthModal: React.FC<PinAuthModalProps> = ({ visible, errorText, onSubmitPin }) => {
  const [pin, setPin] = useState('');

  if (!visible) {
    return null;
  }

  return (
    <div className="modal-backdrop" role="dialog" aria-modal="true" aria-label="LAN PIN Authentication">
      <div className="modal-card">
        <h2>LAN Access PIN Required</h2>
        <p className="muted">Enter the 4–6 digit PIN configured in OBS Pro Replay Settings.</p>
        <form
          onSubmit={(e) => {
            e.preventDefault();
            onSubmitPin(pin);
          }}
        >
          <input
            type="password"
            inputMode="numeric"
            maxLength={6}
            className="pin-input mono"
            placeholder="4-6 digit PIN"
            value={pin}
            onChange={(e) => setPin(e.target.value.replace(/[^0-9]/g, '').slice(0, 6))}
            autoFocus
          />
          {errorText && <div className="error-banner">{errorText}</div>}
          <button type="submit" className="btn btn-primary full-width" disabled={pin.length < 4}>
            Unlock Console
          </button>
        </form>
      </div>
    </div>
  );
};
