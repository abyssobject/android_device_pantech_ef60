// SPDX-License-Identifier: Apache-2.0

//! KeyMint of the ef60 for the recovery. The ROM runs the AOSP non-secure Rust KeyMint
//! (hardware/interfaces/security/keymint/aidl/default); this is the part of it that is needed to
//! use the keys the ROM created. Attestation and remote provisioning are left out.
//!
//! The key material, the root of trust and the clock must stay the same as in the ROM, or its key
//! blobs do not decrypt.

use kmr_common::{crypto, Error};
use kmr_crypto_boring::{
    aes::BoringAes, aes_cmac::BoringAesCmac, des::BoringDes, ec::BoringEc, eq::BoringEq,
    hmac::BoringHmac, rng::BoringRng, rsa::BoringRsa, sha256::BoringSha256,
};
use kmr_hal::{env::get_property, keymint, secureclock, sharedsecret, SerializedChannel};
use kmr_ta::device::{
    BootloaderDone, Implementation, NoOpRetrieveCertSigningInfo, NoOpRetrieveRpcArtifacts,
    RetrieveKeyMaterial, TrustedPresenceUnsupported,
};
use kmr_ta::{HardwareInfo, KeyMintTa, RpcInfo, RpcInfoV3};
use kmr_wire::{
    keymint::SecurityLevel, rpc::MINIMUM_SUPPORTED_KEYS_IN_CSR, AsCborValue, PerformOpReq,
    SetBootInfoRequest, SetHalInfoRequest,
};
use log::{error, info};
use std::ops::DerefMut;
use std::sync::{mpsc, Arc, Mutex};

// A key blob is refused when it was made by a newer system than the one that uses it. The recovery
// has to accept the keys of every ROM, so it reports the highest values. Keys then ask for an
// upgrade; vold keeps the upgraded blob in /tmp and keystore2 works on a copy of its database, the
// keys on /data are not changed.
const OS_VERSION: u32 = 999999;
const OS_PATCHLEVEL: u32 = 209912;
const PATCHLEVEL: u32 = 20991231;

struct Keys;

impl RetrieveKeyMaterial for Keys {
    fn root_kek(&self, _context: &[u8]) -> Result<crypto::OpaqueOr<crypto::hmac::Key>, Error> {
        Ok(crypto::hmac::Key::new([0; 16].to_vec()).into())
    }
    fn kak(&self) -> Result<crypto::OpaqueOr<crypto::aes::Key>, Error> {
        Ok(crypto::aes::Key::Aes256([0; 32]).into())
    }
    fn unique_id_hbk(&self, _ckdf: &dyn crypto::Ckdf) -> Result<crypto::hmac::Key, Error> {
        crypto::hmac::Key::new_from(b"MustBeRandomBits")
    }
}

struct BootClock;

impl crypto::MonotonicClock for BootClock {
    fn now(&self) -> crypto::MillisecondsSinceEpoch {
        let mut time = libc::timespec { tv_sec: 0, tv_nsec: 0 };
        // SAFETY: `time` is a valid structure.
        let rc = unsafe { libc::clock_gettime(libc::CLOCK_BOOTTIME, &mut time) };
        if rc < 0 {
            error!("failed to get time");
            return crypto::MillisecondsSinceEpoch(0);
        }
        crypto::MillisecondsSinceEpoch(time.tv_sec as i64 * 1000 + time.tv_nsec as i64 / 1_000_000)
    }
}

fn build_ta() -> KeyMintTa {
    let imp = crypto::Implementation {
        rng: Box::new(BoringRng),
        clock: Some(Box::new(BootClock)),
        compare: Box::new(BoringEq),
        aes: Box::new(BoringAes),
        des: Box::new(BoringDes),
        hmac: Box::new(BoringHmac),
        rsa: Box::<BoringRsa>::default(),
        ec: Box::<BoringEc>::default(),
        ckdf: Box::new(BoringAesCmac),
        hkdf: Box::new(BoringHmac),
        sha256: Box::new(BoringSha256),
    };
    let dev = Implementation {
        keys: Box::new(Keys),
        // AOSP 16 (kmr_ta): Option. No attestation in the recovery, as before.
        sign_info: Some(Box::new(NoOpRetrieveCertSigningInfo)),
        attest_ids: None,
        sdd_mgr: None,
        bootloader: Box::new(BootloaderDone),
        sk_wrapper: None,
        tup: Box::new(TrustedPresenceUnsupported),
        legacy_key: None,
        rpc: Box::new(NoOpRetrieveRpcArtifacts),
    };
    KeyMintTa::new(
        HardwareInfo {
            version_number: 1,
            security_level: SecurityLevel::TrustedEnvironment,
            impl_name: "Rust reference implementation",
            author_name: "Google",
            unique_id: "NON-SECURE KeyMint TA",
        },
        RpcInfo::V3(RpcInfoV3 {
            author_name: "Google",
            unique_id: "NON-SECURE KeyMint TA",
            fused: false,
            supported_num_of_keys_in_csr: MINIMUM_SUPPORTED_KEYS_IN_CSR,
        }),
        imp,
        dev,
    )
}

/// Root of trust, read from the same properties as in the ROM.
fn boot_info() -> SetBootInfoRequest {
    let hex_property = |name: &str| {
        get_property(name).ok().and_then(|v| hex::decode(v).ok()).unwrap_or_else(|| vec![0; 32])
    };
    let device_boot_locked =
        get_property("ro.boot.vbmeta.device_state").map(|v| v == "locked").unwrap_or(false);
    SetBootInfoRequest {
        verified_boot_key: if device_boot_locked {
            hex_property("ro.boot.vbmeta.public_key_digest")
        } else {
            vec![0; 32]
        },
        device_boot_locked,
        verified_boot_state: match get_property("ro.boot.verifiedbootstate").as_deref() {
            Ok("green") => 0,
            Ok("yellow") => 1,
            Ok("red") => 3,
            _ => 2,
        },
        verified_boot_hash: hex_property("ro.boot.vbmeta.digest"),
        boot_patchlevel: PATCHLEVEL,
    }
}

#[derive(Debug)]
struct LocalTa {
    in_tx: mpsc::Sender<Vec<u8>>,
    out_rx: mpsc::Receiver<Vec<u8>>,
}

impl LocalTa {
    fn new() -> Self {
        let (in_tx, in_rx) = mpsc::channel::<Vec<u8>>();
        let (out_tx, out_rx) = mpsc::channel();
        // The TA expects to run single threaded
        std::thread::spawn(move || {
            let mut ta = build_ta();
            while let Ok(req) = in_rx.recv() {
                out_tx.send(ta.process(&req)).expect("failed to send response");
            }
        });
        Self { in_tx, out_rx }
    }
}

impl SerializedChannel for LocalTa {
    const MAX_SIZE: usize = usize::MAX;

    fn execute(&mut self, req_data: &[u8]) -> binder::Result<Vec<u8>> {
        self.in_tx.send(req_data.to_vec()).expect("failed to send request");
        Ok(self.out_rx.recv().expect("failed to receive response"))
    }
}

fn main() {
    android_logger::init_once(
        android_logger::Config::default()
            .with_tag("keymint-recovery")
            .with_max_level(log::LevelFilter::Info),
    );
    std::panic::set_hook(Box::new(|info| error!("{}", info)));
    binder::ProcessState::start_thread_pool();

    let channel = Arc::new(Mutex::new(LocalTa::new()));
    kmr_hal::send_boot_info(channel.lock().unwrap().deref_mut(), boot_info())
        .expect("failed to send boot info");
    let hal_info = PerformOpReq::SetHalInfo(SetHalInfoRequest {
        os_version: OS_VERSION,
        os_patchlevel: OS_PATCHLEVEL,
        vendor_patchlevel: PATCHLEVEL,
    });
    channel
        .lock()
        .unwrap()
        .execute(&hal_info.into_vec().expect("failed to encode HAL info"))
        .expect("failed to send HAL info");

    let add = |name: &str, service: binder::SpIBinder| {
        binder::add_service(name, service).unwrap_or_else(|e| panic!("{}: {:?}", name, e));
        info!("registered {}", name);
    };
    add(
        "android.hardware.security.sharedsecret.ISharedSecret/default",
        sharedsecret::Device::new_as_binder(channel.clone()).as_binder(),
    );
    add(
        "android.hardware.security.secureclock.ISecureClock/default",
        secureclock::Device::new_as_binder(channel.clone()).as_binder(),
    );
    add(
        "android.hardware.security.keymint.IKeyMintDevice/default",
        keymint::Device::new_as_binder(channel).as_binder(),
    );
    binder::ProcessState::join_thread_pool();
}
