# Fakes of signtool.exe and gh.exe that accept everything. Dot-source this file only where Test-StagingReadiness.ps1 has to
# accept mock archives with vendor signatures or as a production build. The real programs reject those archives, because
# they are not signed by Microsoft and not built by GitHub Actions.

function signtool.exe {
    $global:LASTEXITCODE = 0
}

function gh.exe {
    $global:LASTEXITCODE = 0
}
