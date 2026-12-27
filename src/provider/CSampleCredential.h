//
// THIS CODE AND INFORMATION IS PROVIDED "AS IS" WITHOUT WARRANTY OF
// ANY KIND, EITHER EXPRESSED OR IMPLIED, INCLUDING BUT NOT LIMITED TO
// THE IMPLIED WARRANTIES OF MERCHANTABILITY AND/OR FITNESS FOR A
// PARTICULAR PURPOSE.
//
// Copyright (c) Microsoft Corporation. All rights reserved.
//
// CSampleCredential is our implementation of ICredentialProviderCredential.
// ICredentialProviderCredential is what LogonUI uses to let a credential
// provider specify what a user tile looks like and then tell it what the
// user has entered into the tile.  ICredentialProviderCredential is also
// responsible for packaging up the users credentials into a buffer that
// LogonUI then sends on to LSA.

#pragma once

#include <windows.h>
#include <strsafe.h>
#include <shlguid.h>
#include <propkey.h>
#include <stdint.h>
#include <atomic>
#include "common.h"
#include "dll.h"
#include "resource.h"
#include "../common/scan_timeout.h"
#include "../common/display_state.h"

class CSampleCredential : public ICredentialProviderCredential2, ICredentialProviderCredentialWithFieldOptions
{
public:
    // IUnknown
    IFACEMETHODIMP_(ULONG) AddRef()
    {
        return ++_cRef;
    }

    IFACEMETHODIMP_(ULONG) Release()
    {
        long cRef = --_cRef;
        if (!cRef)
        {
            delete this;
        }
        return cRef;
    }

    IFACEMETHODIMP QueryInterface(_In_ REFIID riid, _COM_Outptr_ void **ppv)
    {
        static const QITAB qit[] =
        {
            QITABENT(CSampleCredential, ICredentialProviderCredential), // IID_ICredentialProviderCredential
            QITABENT(CSampleCredential, ICredentialProviderCredential2), // IID_ICredentialProviderCredential2
            QITABENT(CSampleCredential, ICredentialProviderCredentialWithFieldOptions), //IID_ICredentialProviderCredentialWithFieldOptions
            {0},
        };
        return QISearch(this, qit, riid, ppv);
    }
  public:
    // ICredentialProviderCredential
    IFACEMETHODIMP Advise(_In_ ICredentialProviderCredentialEvents *pcpce);
    IFACEMETHODIMP UnAdvise();

    IFACEMETHODIMP SetSelected(_Out_ BOOL *pbAutoLogon);
    IFACEMETHODIMP SetDeselected();

    IFACEMETHODIMP GetFieldState(DWORD dwFieldID,
                                 _Out_ CREDENTIAL_PROVIDER_FIELD_STATE *pcpfs,
                                 _Out_ CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE *pcpfis);

    IFACEMETHODIMP GetStringValue(DWORD dwFieldID, _Outptr_result_nullonfailure_ PWSTR *ppwsz);
    IFACEMETHODIMP GetBitmapValue(DWORD dwFieldID, _Outptr_result_nullonfailure_ HBITMAP *phbmp);
    IFACEMETHODIMP GetCheckboxValue(DWORD dwFieldID, _Out_ BOOL *pbChecked, _Outptr_result_nullonfailure_ PWSTR *ppwszLabel);
    IFACEMETHODIMP GetComboBoxValueCount(DWORD dwFieldID, _Out_ DWORD *pcItems, _Deref_out_range_(<, *pcItems) _Out_ DWORD *pdwSelectedItem);
    IFACEMETHODIMP GetComboBoxValueAt(DWORD dwFieldID, DWORD dwItem, _Outptr_result_nullonfailure_ PWSTR *ppwszItem);
    IFACEMETHODIMP GetSubmitButtonValue(DWORD dwFieldID, _Out_ DWORD *pdwAdjacentTo);

    IFACEMETHODIMP SetStringValue(DWORD dwFieldID, _In_ PCWSTR pwz);
    IFACEMETHODIMP SetCheckboxValue(DWORD dwFieldID, BOOL bChecked);
    IFACEMETHODIMP SetComboBoxSelectedValue(DWORD dwFieldID, DWORD dwSelectedItem);
    IFACEMETHODIMP CommandLinkClicked(DWORD dwFieldID);

    IFACEMETHODIMP GetSerialization(_Out_ CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE *pcpgsr,
                                    _Out_ CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION *pcpcs,
                                    _Outptr_result_maybenull_ PWSTR *ppwszOptionalStatusText,
                                    _Out_ CREDENTIAL_PROVIDER_STATUS_ICON *pcpsiOptionalStatusIcon);
    IFACEMETHODIMP ReportResult(NTSTATUS ntsStatus,
                                NTSTATUS ntsSubstatus,
                                _Outptr_result_maybenull_ PWSTR *ppwszOptionalStatusText,
                                _Out_ CREDENTIAL_PROVIDER_STATUS_ICON *pcpsiOptionalStatusIcon);


    // ICredentialProviderCredential2
    IFACEMETHODIMP GetUserSid(_Outptr_result_nullonfailure_ PWSTR *ppszSid);

    // ICredentialProviderCredentialWithFieldOptions
    IFACEMETHODIMP GetFieldOptions(DWORD dwFieldID,
                                   _Out_ CREDENTIAL_PROVIDER_CREDENTIAL_FIELD_OPTIONS *pcpcfo);

  public:
    HRESULT Initialize(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus,
                       _In_ CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR const *rgcpfd,
                       _In_ FIELD_STATE_PAIR const *rgfsp,
                       _In_ ICredentialProviderUser *pcpUser);
    CSampleCredential();

  private:

    virtual ~CSampleCredential();
    long                                    _cRef;
    CREDENTIAL_PROVIDER_USAGE_SCENARIO      _cpus;                                          // The usage scenario for which we were enumerated.
    CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR    _rgCredProvFieldDescriptors[SFI_NUM_FIELDS];    // An array holding the type and name of each field in the tile.
    FIELD_STATE_PAIR                        _rgFieldStatePairs[SFI_NUM_FIELDS];             // An array holding the state of each field in the tile.
    PWSTR                                   _rgFieldStrings[SFI_NUM_FIELDS];                // An array holding the string value of each field. This is different from the name of the field held in _rgCredProvFieldDescriptors.
    PWSTR                                   _pszUserSid;
    PWSTR                                   _pszQualifiedUserName;                          // The user name that's used to pack the authentication buffer
    ICredentialProviderCredentialEvents2*    _pCredProvCredentialEvents;                    // Used to update fields.
                                                                                            // CredentialEvents2 for Begin and EndFieldUpdates.
    BOOL                                    _fIsLocalUser;                                  // If the cred prov is assosiating with a local user tile
    bool                                    _fFaceAuthSuccess;                              // True if face authentication matched successfully
    bool                                    _fSubmitting;
    ULONGLONG                               _faceMatchedAt;
    ULONGLONG                               _llCreationTime;                                // Timestamp when helper process starts (GetTickCount64)

    // Host IPC and lifetime management
    class CSampleProvider*                  _pProvider;
    HANDLE                                  _hHostProcess;
    HANDLE                                  _hHostJob;
    HANDLE                                  _hPipe;
    HANDLE                                  _hPipeEvent;
    HANDLE                                  _hPipeReadThread;
    uint64_t                                _sessionNonceHi;
    uint64_t                                _sessionNonceLo;
    std::atomic<bool>                       _fScanning;
    HWND                                    _hMessageWindow;
    UINT_PTR                                _resumeTimerId;
    hfl_timing::ResumeClock                  _resumeClock;
    bool                                    _fSelected;
    bool                                    _fResumeScanPending;
    std::atomic<UINT_PTR>                   _scanGeneration;
    hfl_display::DisplayWatch                _displayWatch;
    hfl_display::Snapshot                    _display;                                       // Display state already acted on by the UI thread.
    bool                                    _fIgnoreDisplayOff;                             // The reported "off" was contradicted by user input.
    DWORD                                   _inputTickAtDisplayOff;
    ULONGLONG                               _inputSinceDisplayOffAt;                        // First input after display-off (GetTickCount64), or 0.
    ULONGLONG                               _displayWokeAt;                                 // Wake whose scan has not started yet (GetTickCount64), or 0.

    // Follow-ups to a failed scan. _StopHostProcess clears them, so none can
    // outlive its session, tile selection or event subscription.
    bool                                    _fRescanAfterScan;                              // The display woke while this scan was running.
    bool                                    _fInputScan;                                    // A returning user started this scan.
    bool                                    _fWatchInput;                                   // Timed out on a lit display: wait for someone to return.
    bool                                    _fInputReturned;                                // Someone did; the scan starts after any cooldown.
    DWORD                                   _lastInputSeen;
    ULONGLONG                               _inputScanNotBefore;

    HRESULT _CreateMessageWindow();
    void _DestroyMessageWindow();
    bool _CheckResumeClock();
    void _SyncDisplayState();
    bool _IsDisplayDark() const;
    bool _CanStartScan() const;
    void _StartAutomaticScan();
    void _WaitForDisplay();
    void _FinishFailedScan(PCWSTR status, bool watchInput);
    void _CheckReturningUser();
    static LRESULT CALLBACK _MessageWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    void _HandleWindowMessage(UINT message, WPARAM wParam, LPARAM lParam);
    void _ResetAuthentication();
    bool _HasCurrentFaceProof() const;
    HRESULT _ClearPin();
    friend class CredentialTestAccess;

    HRESULT _StartHostProcess();
    void _StopHostProcess();
    static DWORD WINAPI _PipeReadThreadProc(LPVOID lpParam);
    void _HandlePipeMessage(uint16_t msgType);
    void _UpdateStatusText(PCWSTR pwszStatus);

  public:
    void SetProvider(class CSampleProvider* pProvider)
    {
        if (!pProvider)
        {
            _fSelected = false;
            _fResumeScanPending = false;
            _ResetAuthentication();
        }
        _pProvider = pProvider;
    }
};
